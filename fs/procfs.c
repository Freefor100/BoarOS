#include <kernel/aio.h>
#include <kernel/block.h>
#include <kernel/accounting.h>
#include "mount_context.h"
#include "lease.h"
#include "pipe_internal.h"
#include "vfs_objects.h"
#include <kernel/credentials.h>
#include <kernel/fanotify.h>
#include <kernel/hugetlb.h>
#include <kernel/mm.h>
#include <arch/mmu.h>
#include <kernel/bpf.h>

#include <arch/context.h>
#include <arch/smp.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/features.h>
#include <arch/aarch64/sme.h>
#include <arch/aarch64/sve.h>
#include <arch/aarch64/tagged.h>
#elif !defined(BOAROS_ARCH_LOONGARCH)
#include <arch/riscv/hwprobe.h>
#endif
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/fanotify.h>
#include <kernel/inotify.h>
#include <kernel/fs_context.h>
#include <kernel/keys.h>
#include <kernel/open_file.h>
#include <kernel/mqueue.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/procfs.h>
#include <kernel/tmpfs.h>
#include <kernel/devpts.h>
#include <kernel/proc_task.h>
#include <kernel/scheduler.h>
#include <kernel/task.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/uts.h>
#include <kernel/tty_task.h>
#include <kernel/socket.h>
#include <kernel/net_namespace.h>
#include <kernel/bpf.h>
#include <kernel/shm.h>
#include <kernel/ipc_namespace.h>
#include "cgroup_internal.h"
#include <kernel/sem.h>
#include <kernel/msg.h>
#include <kernel/namespace.h>
#include <kernel/vfs.h>

#include <stdint.h>
#include <string.h>

#ifdef BOAROS_PROC_CONFIG
#include "proc-config.h"
#endif

#define PROC_ROOT_INODE UINT64_C(1)
#define PROC_MEMINFO_INODE UINT64_C(2)
#define PROC_UPTIME_INODE UINT64_C(3)
#define PROC_SELF_INODE UINT64_C(4)
#define PROC_MOUNTS_INODE UINT64_C(5)
#define PROC_SYS_INODE UINT64_C(6)
#define PROC_KERNEL_INODE UINT64_C(7)
#define PROC_RT_PERIOD_INODE UINT64_C(8)
#define PROC_RT_RUNTIME_INODE UINT64_C(9)
#define PROC_COST_INODE UINT64_C(10)
#define PROC_COST_CONTROL_INODE UINT64_C(11)
#define PROC_NETWORK_STATS_INODE UINT64_C(12)
#define PROC_MEMORY_STATS_INODE UINT64_C(13)
#define PROC_PID_MAX_INODE UINT64_C(14)
#define PROC_THREAD_SELF_INODE UINT64_C(15)
#define PROC_SYSVIPC_INODE UINT64_C(16)
#define PROC_SYSVIPC_SHM_INODE UINT64_C(17)
#define PROC_SYSVIPC_SEM_INODE UINT64_C(18)
#define PROC_SYSVIPC_MSG_INODE UINT64_C(19)
#define PROC_NET_INODE UINT64_C(20)
#define PROC_NET_ROUTE_INODE UINT64_C(21)
#define PROC_UNPRIVILEGED_BPF_INODE UINT64_C(22)
#define PROC_HOSTNAME_INODE UINT64_C(23)
#define PROC_DOMAINNAME_INODE UINT64_C(24)
#define PROC_RR_TIMESLICE_INODE UINT64_C(25)
#define PROC_VM_INODE UINT64_C(26)
#define PROC_NR_HUGEPAGES_INODE UINT64_C(27)
#define PROC_FS_INODE UINT64_C(28)
#define PROC_AIO_NR_INODE UINT64_C(29)
#define PROC_AIO_MAX_NR_INODE UINT64_C(30)
#define PROC_KPAGEFLAGS_INODE UINT64_C(31)
#define PROC_DROP_CACHES_INODE UINT64_C(32)
#define PROC_CACHE_PRESSURE_INODE UINT64_C(33)
#define PROC_FILESYSTEMS_INODE UINT64_C(34)
#define PROC_LEASE_BREAK_TIME_INODE UINT64_C(35)
#define PROC_PIPE_MAX_SIZE_INODE UINT64_C(36)
#define PROC_CPUINFO_INODE UINT64_C(37)
#define PROC_KEYS_INODE UINT64_C(38)
#define PROC_KEY_QUOTA_FIRST_INODE UINT64_C(39)
#define PROC_IPC_LIMIT_FIRST_INODE (PROC_KEY_QUOTA_FIRST_INODE + KERNEL_KEY_QUOTA_COUNT)
#define PROC_STAT_INODE (PROC_IPC_LIMIT_FIRST_INODE + KERNEL_SHM_LIMIT_MNI + 1U)
#define PROC_DISKSTATS_INODE (PROC_STAT_INODE + 1U)
#define PROC_VERSION_INODE (PROC_DISKSTATS_INODE + 1U)
#define PROC_TAINTED_INODE (PROC_VERSION_INODE + 1U)
#define PROC_ABI_INODE (PROC_TAINTED_INODE + 1U)
#define PROC_SVE_DEFAULT_INODE (PROC_ABI_INODE + 1U)
#define PROC_TAGGED_ADDR_DISABLED_INODE (PROC_SVE_DEFAULT_INODE + 1U)
#define PROC_SYS_NET_INODE (PROC_TAGGED_ADDR_DISABLED_INODE + 1U)
#define PROC_SYS_IPV4_INODE (PROC_SYS_NET_INODE + 1U)
#define PROC_SYS_IPV4_CONF_INODE (PROC_SYS_IPV4_INODE + 1U)
#define PROC_SYS_IPV4_ALL_INODE (PROC_SYS_IPV4_CONF_INODE + 1U)
#define PROC_IGMP_MEMBERSHIPS_INODE (PROC_SYS_IPV4_ALL_INODE + 1U)
#define PROC_IGMP_SOURCE_LIMIT_INODE (PROC_IGMP_MEMBERSHIPS_INODE + 1U)
#define PROC_IGMP_ALL_VERSION_INODE (PROC_IGMP_SOURCE_LIMIT_INODE + 1U)
#define PROC_SYS_NET_CORE_INODE (PROC_IGMP_ALL_VERSION_INODE + 1U)
#define PROC_RMEM_MAX_INODE (PROC_SYS_NET_CORE_INODE + 1U)
#define PROC_WMEM_MAX_INODE (PROC_RMEM_MAX_INODE + 1U)
/* Non-initial network namespaces expose the same values with read-only entries. */
#define PROC_RMEM_MAX_RO_INODE (PROC_WMEM_MAX_INODE + 1U)
#define PROC_WMEM_MAX_RO_INODE (PROC_RMEM_MAX_RO_INODE + 1U)
#define PROC_SYS_IPV4_DEFAULT_INODE (PROC_WMEM_MAX_RO_INODE + 1U)
#define PROC_REDIRECT_DEFAULT_INODE (PROC_SYS_IPV4_DEFAULT_INODE + 1U)
#define PROC_IGMP_INTERFACE_INODE ((uint64_t)KERNEL_NET_INTERFACE_KEY_LIMIT)
#define PROC_IGMP_VERSION_INODE (2U * PROC_IGMP_INTERFACE_INODE)
#define PROC_REDIRECT_INODE(control) ((3U + (control)) * PROC_IGMP_INTERFACE_INODE)
#define PROC_IPV4_TAG_INODE PROC_REDIRECT_INODE(KERNEL_IPV4_REDIRECT_CONTROL_COUNT)
#define PROC_IPV4_TAG_DEFAULT_INODE (PROC_REDIRECT_DEFAULT_INODE + KERNEL_IPV4_REDIRECT_CONTROL_COUNT)
#define PROC_KEY_USERS_INODE (PROC_IPV4_TAG_DEFAULT_INODE + 1U)
#define PROC_SME_DEFAULT_INODE (PROC_KEY_USERS_INODE + 1U)
#define PROC_CONFIG_INODE (PROC_SME_DEFAULT_INODE + 1U)
#define PROC_SWAPS_INODE (PROC_CONFIG_INODE + 1U)
#define PROC_MIN_FREE_INODE (PROC_SWAPS_INODE + 1U)
#define PROC_COMPACT_MEMORY_INODE (PROC_MIN_FREE_INODE + 1U)
#define PROC_INOTIFY_INODE (PROC_MIN_FREE_INODE + 2U)
#define PROC_INOTIFY_LIMIT_FIRST_INODE (PROC_INOTIFY_INODE + 1U)
#define PROC_OVERCOMMIT_HUGE_INODE (PROC_INOTIFY_LIMIT_FIRST_INODE + KERNEL_INOTIFY_LIMIT_COUNT)
#define PROC_PIPE_SOFT_INODE (PROC_OVERCOMMIT_HUGE_INODE + 1U)
#define PROC_PIPE_HARD_INODE (PROC_PIPE_SOFT_INODE + 1U)
#define PROC_MQUEUE_INODE (PROC_PIPE_HARD_INODE + 1U)
#define PROC_MQUEUE_FIRST_INODE (PROC_MQUEUE_INODE + 1U)
#define PROC_MQUEUE_LIMIT_COUNT (KERNEL_MQ_DEFAULT_MSGSIZE - KERNEL_MQ_LIMIT_QUEUES + 1U)
#define PROC_MSG_MAX_INODE (PROC_MQUEUE_FIRST_INODE + PROC_MQUEUE_LIMIT_COUNT)
#define PROC_MSG_MNB_INODE (PROC_MSG_MAX_INODE + 1U)
#define PROC_MSG_MNI_INODE (PROC_MSG_MNB_INODE + 1U)
#define PROC_SEM_LIMIT_INODE (PROC_MSG_MNI_INODE + 1U)
#define PROC_THREADS_MAX_INODE (PROC_SEM_LIMIT_INODE + 1U)
#define PROC_FAN_INODE UINT64_C(460)
#define PROC_FAN_FIRST (PROC_FAN_INODE + 1U)
#define PROC_SYS_USER_INODE (PROC_FAN_FIRST + 3U)
#define PROC_USER_FAN_FIRST (PROC_SYS_USER_INODE + 1U)
#define PROC_OVERCOMMIT_MEMORY_INODE (PROC_USER_FAN_FIRST + 2U)
static const char *const fan_global_names[]={"max_user_groups","max_user_marks","max_queued_events"};
static const char *const fan_user_names[]={"max_fanotify_groups","max_fanotify_marks"};
static bool proc_fan_local(uint64_t inode)
{ return inode-PROC_USER_FAN_FIRST<2U; }
static bool proc_fan_limit(uint64_t inode)
{ return inode-PROC_FAN_FIRST<3U || proc_fan_local(inode); }
#include <kernel/swap.h>

static int proc_is_pipe_limit(uint64_t inode)
{
    return inode==PROC_PIPE_SOFT_INODE || inode==PROC_PIPE_HARD_INODE;
}

static bool proc_vm_readonly(uint64_t inode)
{
    return inode==PROC_MIN_FREE_INODE || inode==PROC_OVERCOMMIT_MEMORY_INODE;
}

static int proc_vm_trigger(uint64_t inode)
{
    return inode==PROC_DROP_CACHES_INODE || inode==PROC_COMPACT_MEMORY_INODE;
}

static int proc_huge_limit(uint64_t inode)
{
    return inode==PROC_NR_HUGEPAGES_INODE || inode==PROC_OVERCOMMIT_HUGE_INODE;
}

static int proc_ipv4_tag_value(uint64_t inode)
{
    return inode==PROC_IPV4_TAG_DEFAULT_INODE ||
           (inode>=PROC_IPV4_TAG_INODE && inode<PROC_IPV4_TAG_INODE+PROC_IGMP_INTERFACE_INODE);
}

static int proc_redirect_value(uint64_t inode)
{
    return (inode>=PROC_REDIRECT_DEFAULT_INODE &&
            inode<PROC_REDIRECT_DEFAULT_INODE+KERNEL_IPV4_REDIRECT_CONTROL_COUNT) ||
           (inode>=PROC_REDIRECT_INODE(0) && inode<PROC_REDIRECT_INODE(KERNEL_IPV4_REDIRECT_CONTROL_COUNT));
}

static int proc_igmp_interface(uint64_t inode)
{ return inode > PROC_IGMP_INTERFACE_INODE && inode < PROC_IGMP_VERSION_INODE; }

static int proc_socket_buffer_value(uint64_t inode)
{
    return inode>=PROC_RMEM_MAX_INODE && inode<=PROC_WMEM_MAX_RO_INODE;
}

static uint64_t proc_net_entry_inode(uint64_t directory,uint64_t inode)
{
    if (proc_redirect_value(inode)) {
        if (proc_igmp_interface(directory)) return inode+(directory-PROC_IGMP_INTERFACE_INODE);
        if (directory==PROC_SYS_IPV4_DEFAULT_INODE)
            return PROC_REDIRECT_DEFAULT_INODE+(inode-PROC_REDIRECT_INODE(0))/PROC_IGMP_INTERFACE_INODE;
    } else if (inode==PROC_IPV4_TAG_INODE) {
        if (proc_igmp_interface(directory)) return inode+(directory-PROC_IGMP_INTERFACE_INODE);
        if (directory==PROC_SYS_IPV4_DEFAULT_INODE) return PROC_IPV4_TAG_DEFAULT_INODE;
    } else if (inode==PROC_IGMP_ALL_VERSION_INODE && proc_igmp_interface(directory))
        return PROC_IGMP_VERSION_INODE+(directory-PROC_IGMP_INTERFACE_INODE);
    if (directory==PROC_SYS_NET_CORE_INODE && kernel_netns_current()!=kernel_netns_initial())
        return inode+(PROC_RMEM_MAX_RO_INODE-PROC_RMEM_MAX_INODE);
    return inode;
}

static int proc_net_control_directory(uint64_t inode)
{
    return (inode >= PROC_SYS_NET_INODE && inode <= PROC_SYS_IPV4_ALL_INODE) ||
           proc_igmp_interface(inode) || inode==PROC_SYS_NET_CORE_INODE || inode==PROC_SYS_IPV4_DEFAULT_INODE;
}

static int proc_igmp_value(uint64_t inode)
{
    return (inode >= PROC_IGMP_MEMBERSHIPS_INODE && inode <= PROC_IGMP_ALL_VERSION_INODE) ||
        (inode > PROC_IGMP_VERSION_INODE && inode < PROC_IGMP_VERSION_INODE + PROC_IGMP_INTERFACE_INODE);
}

static int proc_net_control_value(uint64_t inode)
{
    return proc_igmp_value(inode) || proc_socket_buffer_value(inode) ||
           proc_redirect_value(inode) || proc_ipv4_tag_value(inode);
}

#define PROC_TAINT_MASK ((1U << 20) - 1U)
static uint32_t kernel_taint_flags;
#if defined(BOAROS_ARCH_AARCH64)
static const struct proc_abi_entry {
    const char *name;
    uint64_t inode;
    unsigned (*max_vl)(void);
} proc_abi_entries[] = {
    {".", PROC_ABI_INODE, NULL}, {"..", PROC_SYS_INODE, NULL},
    {"sve_default_vector_length", PROC_SVE_DEFAULT_INODE, aarch64_sve_max_vl},
    {"tagged_addr_disabled", PROC_TAGGED_ADDR_DISABLED_INODE, NULL},
    {"sme_default_vector_length", PROC_SME_DEFAULT_INODE, aarch64_sme_max_vl},
};
#endif

static int proc_abi_control(uint64_t inode)
{
    return inode == PROC_SVE_DEFAULT_INODE || inode == PROC_SME_DEFAULT_INODE ||
           inode == PROC_TAGGED_ADDR_DISABLED_INODE;
}

static const char *const proc_key_quota_names[KERNEL_KEY_QUOTA_COUNT] = {
    [KERNEL_KEY_QUOTA_MAXKEYS] = "maxkeys",
    [KERNEL_KEY_QUOTA_MAXBYTES] = "maxbytes",
    [KERNEL_KEY_QUOTA_ROOT_MAXKEYS] = "root_maxkeys",
    [KERNEL_KEY_QUOTA_ROOT_MAXBYTES] = "root_maxbytes",
};

static int proc_is_key_quota(uint64_t inode)
{
    return inode - PROC_KEY_QUOTA_FIRST_INODE < KERNEL_KEY_QUOTA_COUNT;
}

static const char *const proc_inotify_limit_names[KERNEL_INOTIFY_LIMIT_COUNT] = {
    [KERNEL_INOTIFY_MAX_INSTANCES] = "max_user_instances",
    [KERNEL_INOTIFY_MAX_WATCHES] = "max_user_watches",
    [KERNEL_INOTIFY_MAX_EVENTS] = "max_queued_events",
};

static int proc_is_inotify_limit(uint64_t inode)
{
    return inode - PROC_INOTIFY_LIMIT_FIRST_INODE < KERNEL_INOTIFY_LIMIT_COUNT;
}

static const char *const proc_mqueue_limit_names[PROC_MQUEUE_LIMIT_COUNT] = {
    [0] = "queues_max",
    [KERNEL_MQ_LIMIT_MSG - KERNEL_MQ_LIMIT_QUEUES] = "msg_max",
    [KERNEL_MQ_LIMIT_MSGSIZE - KERNEL_MQ_LIMIT_QUEUES] = "msgsize_max",
    [KERNEL_MQ_DEFAULT_MSG - KERNEL_MQ_LIMIT_QUEUES] = "msg_default",
    [KERNEL_MQ_DEFAULT_MSGSIZE - KERNEL_MQ_LIMIT_QUEUES] = "msgsize_default",
};

static int proc_is_ipc_limit(uint64_t inode)
{
    return inode - PROC_IPC_LIMIT_FIRST_INODE <= KERNEL_SHM_LIMIT_MNI ||
        (inode >= PROC_MQUEUE_FIRST_INODE && inode <= PROC_SEM_LIMIT_INODE);
}

static enum kernel_ipc_limit proc_ipc_field(uint64_t inode)
{
    if (inode >= PROC_MSG_MAX_INODE) return KERNEL_MSG_LIMIT_MAX + inode - PROC_MSG_MAX_INODE;
    if (inode >= PROC_MQUEUE_FIRST_INODE) return KERNEL_MQ_LIMIT_QUEUES + inode - PROC_MQUEUE_FIRST_INODE;
    return inode - PROC_IPC_LIMIT_FIRST_INODE;
}

static const struct proc_root_entry {
    const char *name;
    uint64_t inode;
    uint8_t type;
} proc_root_entries[] = {
    {".", PROC_ROOT_INODE, 4}, {"..", PROC_ROOT_INODE, 4},
    {"swaps", PROC_SWAPS_INODE, 8},
    {"meminfo", PROC_MEMINFO_INODE, 8}, {"uptime", PROC_UPTIME_INODE, 8},
    {"self", PROC_SELF_INODE, 10}, {"mounts", PROC_MOUNTS_INODE, 10},
    {"sys", PROC_SYS_INODE, 4}, {"thread-self", PROC_THREAD_SELF_INODE, 10},
    {"sysvipc", PROC_SYSVIPC_INODE, 4}, {"net", PROC_NET_INODE, 4},
    {"kpageflags", PROC_KPAGEFLAGS_INODE, 8},
    {"filesystems", PROC_FILESYSTEMS_INODE, 8},
    {"cpuinfo", PROC_CPUINFO_INODE, 8},
    {"stat", PROC_STAT_INODE, 8}, {"diskstats", PROC_DISKSTATS_INODE, 8},
    {"version", PROC_VERSION_INODE, 8},
    {"key-users", PROC_KEY_USERS_INODE, 8},
#ifdef BOAROS_PROC_CONFIG
    {"config.gz", PROC_CONFIG_INODE, 8},
#endif
#if BOAROS_COST_DIAGNOSTICS
    {"boaros_cost", PROC_COST_INODE, 8}, {"boaros_cost_control", PROC_COST_CONTROL_INODE, 8},
    {"boaros_net_stats", PROC_NETWORK_STATS_INODE, 8}, {"boaros_mem_stats", PROC_MEMORY_STATS_INODE, 8},
#endif
};

static const struct proc_root_entry proc_kernel_limits[] = {
    {"shmmax", PROC_IPC_LIMIT_FIRST_INODE + KERNEL_SHM_LIMIT_MAX, 8},
    {"shmall", PROC_IPC_LIMIT_FIRST_INODE + KERNEL_SHM_LIMIT_ALL, 8},
    {"shmmni", PROC_IPC_LIMIT_FIRST_INODE + KERNEL_SHM_LIMIT_MNI, 8},
    {"msgmax", PROC_MSG_MAX_INODE, 8}, {"msgmnb", PROC_MSG_MNB_INODE, 8},
    {"msgmni", PROC_MSG_MNI_INODE, 8}, {"sem", PROC_SEM_LIMIT_INODE, 8},
};
#define PROC_KERNEL_LIMIT_COUNT (sizeof(proc_kernel_limits) / sizeof(proc_kernel_limits[0]))

#define PROC_ROOT_STATIC_COUNT (sizeof(proc_root_entries)/sizeof(proc_root_entries[0]))
#define PROC_TASK_DIR_KIND 10U
#define PROC_TID_DIR_KIND 11U
#define PROC_TID_STAT_KIND 12U
#define PROC_TID_STATUS_KIND 13U
#define PROC_PID_MAPS_KIND 14U
#define PROC_PID_FDINFO_DIR_KIND 15U
#define PROC_PID_FDINFO_KIND 0U /* Dynamic identity distinguishes it from static inodes. */
#define PROC_PID_DIR_KIND 1U
#define PROC_PID_EXE_KIND 2U
#define PROC_PID_CWD_KIND 3U
#define PROC_PID_ROOT_KIND 4U
#define PROC_PID_MOUNTS_KIND 5U
#define PROC_PID_STAT_KIND 6U
#define PROC_PID_STATUS_KIND 7U
#define PROC_PID_FD_DIR_KIND 8U
#define PROC_PID_FD_LINK_KIND 9U
#define PROC_PID_NS_DIR_KIND 16U
#define PROC_PID_MNT_NS_KIND 17U
#define PROC_PID_UTS_NS_KIND 19U
#define PROC_PID_IPC_NS_KIND 20U
#define PROC_PID_COMM_KIND 21U
#define PROC_TID_COMM_KIND 22U
#define PROC_PID_CGROUP_KIND 23U
#define PROC_TID_CGROUP_KIND 24U
#define PROC_PID_FILTER_KIND 25U
#define PROC_FILTER_BITS 0x306U
#define PROC_PID_PID_NS_KIND 26U
#define PROC_PID_CHILDREN_NS_KIND 27U
#define PROC_PID_IO_KIND 28U
#define PROC_IO_BITS 0x308U
#define PROC_PID_PAGEMAP_KIND 29U
#define PROC_PAGEMAP_BITS 0x30aU
#define PROC_PID_TIMERSLACK_KIND 30U
#define PROC_PID_NET_NS_KIND 31U
#define PROC_PID_USER_NS_KIND 32U
#define PROC_PID_UID_MAP_KIND 33U
#define PROC_PID_GID_MAP_KIND 34U
#define PROC_PID_SETGROUPS_KIND 35U
#define PROC_PID_CGROUP_NS_KIND 36U
#define PROC_PID_OOM_ADJ_KIND 37U
#define PROC_OOM_ADJ_BITS 0x318U
#define PROC_PID_SMAPS_KIND 38U
#define PROC_SMAPS_BITS 0x31aU
#define PROC_CGROUP_NS_BITS 0x20eU
#define PROC_USER_NS_BITS 0x20cU
#define PROC_UID_MAP_BITS 0x312U
#define PROC_GID_MAP_BITS 0x314U
#define PROC_SETGROUPS_BITS 0x316U
#define PROC_TIMERSLACK_BITS 0x310U
#define PROC_TIMERSLACK_WRITE_MAX 66U
#define PROC_CGROUP_BITS 0x304U
#define PROC_COMM_BITS 0x302U
#define PROC_NS_DIR_BITS 0x100U
#define PROC_MNT_NS_BITS 0x200U
#define PROC_UTS_NS_BITS 0x202U
#define PROC_IPC_NS_BITS 0x204U
#define PROC_PID_NS_BITS 0x206U
#define PROC_CHILDREN_NS_BITS 0x208U
#define PROC_NET_NS_BITS 0x20aU
#define PROC_MOUNTINFO_BITS 0x300U
#define PROC_PID_MOUNTINFO_KIND 18U
#define PROC_SUPER_MAGIC UINT64_C(0x9fa0)

struct procfs_mount {
    struct kernel_vfs_mount mount;
    struct kernel_vfs_instance instance;
    struct kernel_vfs_backend backend;
    struct kernel_heap *heap;
    uint64_t flags, policy;
    struct kernel_pid_registry *pid_view;
};

#define PROC_HIDE_SHIFT 32U

int kernel_procfs_option(uint64_t *policy,const char *key,size_t key_length,const char *value,size_t length)
{
    if (!value) return -KERNEL_EINVAL;
    if (key_length==6 && !memcmp(key,"subset",6)) {
        if (length==3 && !memcmp(value,"pid",3)) *policy|=KERNEL_PROC_MOUNT_PIDONLY;
        else if (!length) *policy&=~KERNEL_PROC_MOUNT_PIDONLY;
        else return -KERNEL_EINVAL;
        return 0;
    }
    bool hide=key_length==7 && !memcmp(key,"hidepid",7);
    if (!hide && (key_length!=3 || memcmp(key,"gid",3))) return -KERNEL_EINVAL;
    uint32_t number=0;
    if (!length) return -KERNEL_EINVAL;
    if (hide && length==3 && !memcmp(value,"off",3)) number=0;
    else if (hide && length==8 && !memcmp(value,"noaccess",8)) number=1;
    else if (hide && length==9 && !memcmp(value,"invisible",9)) number=2;
    else if (hide && length==10 && !memcmp(value,"ptraceable",10)) number=4;
    else for (size_t i=0;i<length;i++) {
        unsigned digit=(unsigned char)value[i]-'0';
        if (digit>9 || number>(UINT32_MAX-digit)/10) return -KERNEL_EINVAL;
        number=number*10+digit;
    }
    if (hide) {
        if (number!=0 && number!=1 && number!=2 && number!=4) return -KERNEL_EINVAL;
        *policy=(*policy&~(UINT64_C(255)<<PROC_HIDE_SHIFT))|((uint64_t)number<<PROC_HIDE_SHIFT);
    } else {
        *policy=(*policy&~UINT64_C(0xffffffff))|number;
    }
    return 0;
}

int kernel_procfs_parse_options(uint64_t *policy,const char *options)
{
    if (!options) return 0;
    for (const char *at=options;*at;) {
        const char *end=at, *equal=at;
        while (*end && *end!=',') end++;
        while (equal!=end && *equal!='=') equal++;
        if (equal==end) return -KERNEL_EINVAL;
        int result=kernel_procfs_option(policy,at,equal-at,equal+1,end-equal-1);
        if (result) return result;
        at=*end ? end+1 : end;
    }
    return 0;
}

uint64_t kernel_procfs_mount_policy(const struct kernel_vfs_mount *mount)
{
    const struct kernel_vfs_instance *instance=mount->private_data;
    const struct procfs_mount *proc=instance->backend_data;
    return __atomic_load_n(&proc->policy,__ATOMIC_ACQUIRE);
}

void kernel_procfs_publish_policy(struct kernel_vfs_mount *mount,uint64_t policy)
{
    const struct kernel_vfs_instance *instance=mount->private_data;
    struct procfs_mount *proc=instance->backend_data;
    __atomic_store_n(&proc->policy,policy,__ATOMIC_RELEASE);
}

static int proc_visibility(uint64_t policy,kernel_pid_t pid,uint64_t identity,int thread,unsigned minimum)
{
    unsigned hide=(uint8_t)(policy>>PROC_HIDE_SHIFT);
    if (hide<minimum) return 0;
    if (hide!=4 && (uint32_t)policy!=UINT32_MAX &&
        kernel_credentials_in_group(kernel_credentials_current(),(uint32_t)policy)) return 0;
    if (kernel_proc_may_inspect(pid,identity,thread)) return 0;
    return minimum==2 || hide==2 ? -KERNEL_ENOENT : -KERNEL_EPERM;
}

static uint32_t proc_namespace_type(uint8_t kind)
{
    return kind==PROC_PID_MNT_NS_KIND ? KERNEL_NS_MNT :
        kind==PROC_PID_UTS_NS_KIND ? KERNEL_NS_UTS :
        kind==PROC_PID_IPC_NS_KIND ? KERNEL_NS_IPC :
        kind==PROC_PID_PID_NS_KIND ? KERNEL_NS_PID :
        kind==PROC_PID_NET_NS_KIND ? KERNEL_NS_NET :
        kind==PROC_PID_USER_NS_KIND ? KERNEL_NS_USER :
        kind==PROC_PID_CGROUP_NS_KIND ? KERNEL_NS_CGROUP :
        kind==PROC_PID_CHILDREN_NS_KIND ? KERNEL_NS_PID|KERNEL_PROC_PID_FOR_CHILDREN : 0;
}

static const char *proc_namespace_name(uint8_t kind)
{
    return kind==PROC_PID_MNT_NS_KIND ? "mnt" : kind==PROC_PID_UTS_NS_KIND ? "uts" :
        kind==PROC_PID_PID_NS_KIND ? "pid" : kind==PROC_PID_NET_NS_KIND ? "net" :
           kind==PROC_PID_CHILDREN_NS_KIND ? "pid_for_children" : kind==PROC_PID_USER_NS_KIND ? "user" :
           kind==PROC_PID_CGROUP_NS_KIND ? "cgroup" : "ipc";
}

static int proc_user_map_kind(uint8_t kind)
{
    return kind>=PROC_PID_UID_MAP_KIND && kind<=PROC_PID_SETGROUPS_KIND;
}

static uint8_t proc_user_map_lookup(const char *name,size_t length)
{
    if(length==7 && !memcmp(name,"uid_map",7))return PROC_PID_UID_MAP_KIND;
    if(length==7 && !memcmp(name,"gid_map",7))return PROC_PID_GID_MAP_KIND;
    if(length==9 && !memcmp(name,"setgroups",9))return PROC_PID_SETGROUPS_KIND;
    return 0;
}


static uint64_t proc_pid_inode_fd(kernel_pid_t pid, uint64_t identity,
                                  uint8_t kind, uint16_t fd)
{
    if (pid <= 0 || (uint32_t)pid > UINT16_MAX || !identity ||
        identity > (UINT64_MAX >> 30U) || kind > 15U || fd > 1023U)
        __builtin_trap();
    return (identity << 30U) | ((uint64_t)kind << 26U) |
           ((uint64_t)fd << 16U) | (uint32_t)pid;
}

static uint64_t proc_pid_inode(kernel_pid_t pid, uint64_t identity,
                               uint8_t kind)
{
    if (kind == PROC_PID_SMAPS_KIND)
        return proc_pid_inode_fd(pid,identity,PROC_PID_MOUNTS_KIND,PROC_SMAPS_BITS);
    if (kind == PROC_PID_IO_KIND)
        return proc_pid_inode_fd(pid, identity, PROC_PID_MOUNTS_KIND, PROC_IO_BITS);
    if (proc_user_map_kind(kind))
        return proc_pid_inode_fd(pid,identity,PROC_PID_MOUNTS_KIND,
            kind==PROC_PID_UID_MAP_KIND?PROC_UID_MAP_BITS:
            kind==PROC_PID_GID_MAP_KIND?PROC_GID_MAP_BITS:PROC_SETGROUPS_BITS);
    if (kind == PROC_PID_PAGEMAP_KIND)
        return proc_pid_inode_fd(pid, identity, PROC_PID_MOUNTS_KIND, PROC_PAGEMAP_BITS);
    if (kind == PROC_PID_TIMERSLACK_KIND)
        return proc_pid_inode_fd(pid, identity, PROC_PID_MOUNTS_KIND, PROC_TIMERSLACK_BITS);
    if (kind == PROC_PID_OOM_ADJ_KIND)
        return proc_pid_inode_fd(pid,identity,PROC_PID_MOUNTS_KIND,PROC_OOM_ADJ_BITS);
    if (kind == PROC_PID_FILTER_KIND)
        return proc_pid_inode_fd(pid, identity, PROC_PID_MOUNTS_KIND,
            PROC_FILTER_BITS);
    if (kind == PROC_PID_CGROUP_KIND || kind == PROC_TID_CGROUP_KIND)
        return proc_pid_inode_fd(pid, identity, PROC_PID_MOUNTS_KIND,
            PROC_CGROUP_BITS | (kind == PROC_TID_CGROUP_KIND));
    if (kind == PROC_PID_COMM_KIND || kind == PROC_TID_COMM_KIND)
        return proc_pid_inode_fd(pid, identity, PROC_PID_MOUNTS_KIND,
            PROC_COMM_BITS | (kind == PROC_TID_COMM_KIND));
    if (kind == PROC_PID_NS_DIR_KIND || proc_namespace_type(kind) || kind==PROC_PID_MOUNTINFO_KIND)
        return proc_pid_inode_fd(pid,identity,PROC_PID_MOUNTS_KIND,
            kind==PROC_PID_NS_DIR_KIND?PROC_NS_DIR_BITS:kind==PROC_PID_MNT_NS_KIND?PROC_MNT_NS_BITS:
            kind==PROC_PID_UTS_NS_KIND?PROC_UTS_NS_BITS:kind==PROC_PID_IPC_NS_KIND?PROC_IPC_NS_BITS:
            kind==PROC_PID_PID_NS_KIND?PROC_PID_NS_BITS:kind==PROC_PID_CHILDREN_NS_KIND?PROC_CHILDREN_NS_BITS:
            kind==PROC_PID_NET_NS_KIND?PROC_NET_NS_BITS:
            kind==PROC_PID_CGROUP_NS_KIND?PROC_CGROUP_NS_BITS:
            kind==PROC_PID_USER_NS_KIND?PROC_USER_NS_BITS:PROC_MOUNTINFO_BITS);
    if (kind == PROC_TID_STAT_KIND || kind == PROC_TID_STATUS_KIND)
        return proc_pid_inode_fd(pid, identity,
            kind == PROC_TID_STAT_KIND ? PROC_PID_STAT_KIND : PROC_PID_STATUS_KIND, 1U);
    return proc_pid_inode_fd(pid, identity, kind, 0U);
}

/* Kinds 12 and 13 encode thread fd leaves; thread stat/status use an
 * otherwise unused fd bit. This preserves all PID generation and fd bits. */
static uint64_t proc_thread_resource_inode(kernel_pid_t pid, uint64_t identity,
                                            uint8_t kind, uint16_t fd)
{
    if (kind == PROC_PID_NS_DIR_KIND || proc_namespace_type(kind) || proc_user_map_kind(kind) ||
        kind == PROC_PID_SMAPS_KIND || kind == PROC_PID_OOM_ADJ_KIND ||
        kind == PROC_PID_MOUNTINFO_KIND || kind == PROC_PID_IO_KIND || kind == PROC_PID_PAGEMAP_KIND)
        return proc_pid_inode(pid,identity,kind)|(UINT64_C(1)<<16U);
    if (kind == PROC_PID_FD_LINK_KIND || kind == PROC_PID_FDINFO_KIND)
        return proc_pid_inode_fd(pid, identity,
            kind == PROC_PID_FD_LINK_KIND ? 12U : 13U, fd);
    return proc_pid_inode_fd(pid, identity, kind, 1U);
}

static kernel_pid_t proc_inode_pid(uint64_t inode)
{
    return (kernel_pid_t)(inode & UINT64_C(0xffff));
}

static uint64_t proc_inode_identity(uint64_t inode)
{
    return inode >> 30U;
}

static uint8_t proc_inode_kind(uint64_t inode)
{
    uint8_t kind = (uint8_t)((inode >> 26U) & UINT64_C(0x0f));
    if (kind == 12U) return PROC_PID_FD_LINK_KIND;
    if (kind == 13U) return PROC_PID_FDINFO_KIND;
    if (kind == PROC_PID_MOUNTS_KIND) {
        unsigned encoded=(unsigned)(inode>>16U)&0x3feU;
        if(encoded==PROC_NS_DIR_BITS)return PROC_PID_NS_DIR_KIND;
        if(encoded==PROC_MNT_NS_BITS)return PROC_PID_MNT_NS_KIND;
        if(encoded==PROC_UTS_NS_BITS)return PROC_PID_UTS_NS_KIND;
        if(encoded==PROC_IPC_NS_BITS)return PROC_PID_IPC_NS_KIND;
        if(encoded==PROC_PID_NS_BITS)return PROC_PID_PID_NS_KIND;
        if(encoded==PROC_CHILDREN_NS_BITS)return PROC_PID_CHILDREN_NS_KIND;
        if(encoded==PROC_NET_NS_BITS)return PROC_PID_NET_NS_KIND;
        if(encoded==PROC_USER_NS_BITS)return PROC_PID_USER_NS_KIND;
        if(encoded==PROC_CGROUP_NS_BITS)return PROC_PID_CGROUP_NS_KIND;
        if(encoded==PROC_UID_MAP_BITS)return PROC_PID_UID_MAP_KIND;
        if(encoded==PROC_GID_MAP_BITS)return PROC_PID_GID_MAP_KIND;
        if(encoded==PROC_SETGROUPS_BITS)return PROC_PID_SETGROUPS_KIND;
        if(encoded==PROC_MOUNTINFO_BITS)return PROC_PID_MOUNTINFO_KIND;
        if(encoded==PROC_TIMERSLACK_BITS)return PROC_PID_TIMERSLACK_KIND;
        if(encoded==PROC_OOM_ADJ_BITS)return PROC_PID_OOM_ADJ_KIND;
        if(encoded==PROC_SMAPS_BITS)return PROC_PID_SMAPS_KIND;
        if(encoded==PROC_FILTER_BITS)return PROC_PID_FILTER_KIND;
        if(encoded==PROC_IO_BITS)return PROC_PID_IO_KIND;
        if(encoded==PROC_PAGEMAP_BITS)return PROC_PID_PAGEMAP_KIND;
        if(encoded==PROC_CGROUP_BITS)return (inode & (UINT64_C(1)<<16U)) ? PROC_TID_CGROUP_KIND : PROC_PID_CGROUP_KIND;
        if(encoded==PROC_COMM_BITS)return (inode & (UINT64_C(1)<<16U)) ? PROC_TID_COMM_KIND : PROC_PID_COMM_KIND;
    }
    if ((inode & (UINT64_C(1) << 16U)) && kind == PROC_PID_STAT_KIND)
        return PROC_TID_STAT_KIND;
    if ((inode & (UINT64_C(1) << 16U)) && kind == PROC_PID_STATUS_KIND)
        return PROC_TID_STATUS_KIND;
    return kind;
}

static uint16_t proc_inode_fd(uint64_t inode)
{
    return (uint16_t)((inode >> 16U) & UINT64_C(0x03ff));
}

static uint32_t proc_kind_mode(uint8_t kind)
{
    if (kind == PROC_PID_DIR_KIND || kind == PROC_TASK_DIR_KIND || kind == PROC_PID_NS_DIR_KIND ||
        kind == PROC_TID_DIR_KIND) return KERNEL_VFS_S_IFDIR | 0555U;
    if (kind == PROC_PID_FD_DIR_KIND || kind==PROC_PID_FDINFO_DIR_KIND) return KERNEL_VFS_S_IFDIR | 0500U;
    if (kind == PROC_PID_EXE_KIND || kind == PROC_PID_CWD_KIND ||
        kind == PROC_PID_ROOT_KIND || kind == PROC_PID_FD_LINK_KIND || proc_namespace_type(kind))
        return KERNEL_VFS_S_IFLNK | 0777U;
    if (kind == PROC_PID_IO_KIND || kind == PROC_PID_PAGEMAP_KIND)
        return KERNEL_VFS_S_IFREG | 0400U;
    if (kind == PROC_PID_TIMERSLACK_KIND) return KERNEL_VFS_S_IFREG | 0666U;
    return KERNEL_VFS_S_IFREG | ((kind == PROC_PID_COMM_KIND || kind == PROC_TID_COMM_KIND || kind == PROC_PID_FILTER_KIND || kind == PROC_PID_OOM_ADJ_KIND || proc_user_map_kind(kind)) ? 0644U : 0444U);
}

static int proc_inode_is_thread(uint64_t inode)
{
    uint8_t raw = (uint8_t)((inode >> 26U) & 15U);
    return raw == PROC_TID_DIR_KIND || raw == 12U || raw == 13U ||
        ((inode & (UINT64_C(1) << 16U)) &&
         (raw == PROC_PID_EXE_KIND || raw == PROC_PID_CWD_KIND ||
          raw == PROC_PID_ROOT_KIND || raw == PROC_PID_MAPS_KIND ||
          raw == PROC_PID_FD_DIR_KIND || raw == PROC_PID_FDINFO_DIR_KIND ||
          raw == PROC_PID_STAT_KIND || raw == PROC_PID_STATUS_KIND || raw == PROC_PID_MOUNTS_KIND));
}

static uint64_t proc_resource_identity(uint64_t inode)
{
    return proc_inode_identity(inode) |
        (proc_inode_is_thread(inode) ? KERNEL_PROC_THREAD_TARGET : 0U);
}

static int proc_inode_identity_current(uint64_t inode, uint64_t *identity)
{
    return proc_inode_is_thread(inode)
        ? kernel_proc_thread_identity(0, 0, proc_inode_pid(inode), identity)
        : kernel_proc_process_identity(proc_inode_pid(inode), identity);
}

static int proc_parse_pid(const char *name, size_t length, kernel_pid_t *pid)
{
    if (!length || length > 5U || name[0] == '0') return -KERNEL_ENOENT;
    uint32_t value = 0;
    for (size_t i = 0; i < length; i++) {
        if (name[i] < '0' || name[i] > '9') return -KERNEL_ENOENT;
        value = value * 10U + (unsigned)(name[i] - '0');
    }
    if (value > UINT16_MAX) return -KERNEL_ENOENT;
    *pid = (kernel_pid_t)value;
    return 0;
}

static int proc_parse_fd(const char *name, size_t length, int *fd)
{
    if (!length || length > 4U || (name[0] == '0' && length != 1U))
        return -KERNEL_ENOENT;
    unsigned value = 0U;
    for (size_t i = 0U; i < length; i++) {
        if (name[i] < '0' || name[i] > '9') return -KERNEL_ENOENT;
        value = value * 10U + (unsigned)(name[i] - '0');
    }
    if (value >= 1024U) return -KERNEL_ENOENT;
    *fd = (int)value;
    return 0;
}

static size_t decimal(char *buffer, uint64_t value);

static int proc_error(struct kernel_vfs_instance *instance)
{
    (void)instance;
    return 0;
}

static int proc_root(struct kernel_vfs_instance *instance,
                     uint64_t *inode, uint32_t *mode)
{
    (void)instance;
    *inode = PROC_ROOT_INODE;
    *mode = KERNEL_VFS_S_IFDIR | 0555U;
    return 0;
}

static const struct proc_root_entry core_net_entries[] = {
    {"rmem_max", PROC_RMEM_MAX_INODE, 8}, {"wmem_max", PROC_WMEM_MAX_INODE, 8},
};
static const struct proc_root_entry igmp_net_entries[] = {
    {"core", PROC_SYS_NET_CORE_INODE, 4},
    {"ipv4", PROC_SYS_IPV4_INODE, 4},
};
static const struct proc_root_entry igmp_ipv4_entries[] = {
    {"conf", PROC_SYS_IPV4_CONF_INODE, 4},
    {"igmp_max_memberships", PROC_IGMP_MEMBERSHIPS_INODE, 8},
    {"igmp_max_msf", PROC_IGMP_SOURCE_LIMIT_INODE, 8},
};
static const struct proc_root_entry igmp_conf_entries[] = {
    {"all", PROC_SYS_IPV4_ALL_INODE, 4},
    {"default", PROC_SYS_IPV4_DEFAULT_INODE, 4},
};
static const struct proc_root_entry ipv4_conf_values[] = {
    {"accept_redirects", PROC_REDIRECT_INODE(KERNEL_IPV4_ACCEPT_REDIRECTS), 8},
    {"secure_redirects", PROC_REDIRECT_INODE(KERNEL_IPV4_SECURE_REDIRECTS), 8},
    {"shared_media", PROC_REDIRECT_INODE(KERNEL_IPV4_SHARED_MEDIA), 8},
    {"tag", PROC_IPV4_TAG_INODE, 8},
    {"force_igmp_version", PROC_IGMP_ALL_VERSION_INODE, 8},
};

static const struct proc_root_entry *proc_net_control_entries(uint64_t directory,uint64_t *parent,size_t *count)
{
    if (directory==PROC_SYS_NET_INODE) {
        *parent=PROC_SYS_INODE;
        *count=sizeof(igmp_net_entries)/sizeof(igmp_net_entries[0]);
        return igmp_net_entries;
    }
    if (directory==PROC_SYS_NET_CORE_INODE) {
        *parent=PROC_SYS_NET_INODE;
        *count=sizeof(core_net_entries)/sizeof(core_net_entries[0]);
        return core_net_entries;
    }
    if (directory==PROC_SYS_IPV4_INODE) {
        *parent=PROC_SYS_NET_INODE;
        *count=sizeof(igmp_ipv4_entries)/sizeof(igmp_ipv4_entries[0]);
        return igmp_ipv4_entries;
    }
    if (directory==PROC_SYS_IPV4_CONF_INODE) {
        *parent=PROC_SYS_IPV4_INODE;
        *count=sizeof(igmp_conf_entries)/sizeof(igmp_conf_entries[0]);
        return igmp_conf_entries;
    }
    *parent=PROC_SYS_IPV4_CONF_INODE;
    *count=sizeof(ipv4_conf_values)/sizeof(ipv4_conf_values[0]);
    if (directory==PROC_SYS_IPV4_DEFAULT_INODE) (*count)--;
    return ipv4_conf_values;
}

static int proc_net_control_lookup(uint64_t directory,const char *name,size_t length,uint64_t *inode,uint32_t *mode)
{
    uint64_t parent;
    size_t count;
    const struct proc_root_entry *entries=proc_net_control_entries(directory,&parent,&count);
    for (size_t i=0;i<count;i++) {
        if (strlen(entries[i].name)!=length || memcmp(entries[i].name,name,length)) continue;
        *inode=proc_net_entry_inode(directory,entries[i].inode);
        *mode=entries[i].type==4 ? KERNEL_VFS_S_IFDIR|0555U : KERNEL_VFS_S_IFREG|0644U;
        if (*inode==PROC_RMEM_MAX_RO_INODE || *inode==PROC_WMEM_MAX_RO_INODE) *mode &= ~0222U;
        return 0;
    }
    if (directory==PROC_SYS_IPV4_CONF_INODE) {
        unsigned key=kernel_netns_interface_find_key(name,length);
        if (key) {
            *inode=PROC_IGMP_INTERFACE_INODE+key;
            *mode=KERNEL_VFS_S_IFDIR|0555U;
            return 0;
        }
    }
    return -KERNEL_ENOENT;
}

static int proc_net_control_readdir(uint64_t directory,uint64_t position,char *name,size_t name_size,
                             uint64_t *next_position,uint64_t *inode,uint8_t *type)
{
    uint64_t parent;
    size_t count;
    const struct proc_root_entry *entries=proc_net_control_entries(directory,&parent,&count);
    struct proc_root_entry entry;
    char interface[16];
    *next_position=position+1;
    if (position<2) entry=(struct proc_root_entry){position ? ".." : ".",position ? parent : directory,4};
    else if (position-2<count) {
        entry=entries[position-2];
        entry.inode=proc_net_entry_inode(directory,entry.inode);
    } else {
        uint64_t base=2+count;
        if (directory!=PROC_SYS_IPV4_CONF_INODE || position-base>=KERNEL_NET_INTERFACE_KEY_LIMIT) return 0;
        unsigned key=kernel_netns_interface_next_key((unsigned)(position-base),interface);
        if (!key) return 0;
        entry=(struct proc_root_entry){interface,PROC_IGMP_INTERFACE_INODE+key,4};
        *next_position=base+key;
    }
    size_t length=strlen(entry.name)+1;
    if (length>name_size) return -KERNEL_ERANGE;
    memcpy(name,entry.name,length);
    *inode=entry.inode;
    *type=entry.type;
    return 1;
}

static int proc_lookup(struct kernel_vfs_instance *instance, uint64_t parent,
                       const char *name, size_t length,
                       uint64_t *inode, uint32_t *mode)
{
    struct procfs_mount *proc=instance->backend_data;
    uint64_t policy=__atomic_load_n(&proc->policy,__ATOMIC_ACQUIRE);
    if ((policy&KERNEL_PROC_MOUNT_PIDONLY) && parent==PROC_ROOT_INODE && length &&
        (name[0]<'0' || name[0]>'9') && name[0]!='.' &&
        !(length==4 && !memcmp(name,"self",4)) &&
        !(length==11 && !memcmp(name,"thread-self",11))) return -KERNEL_ENOENT;
    if (parent == PROC_NET_INODE) {
        if (length != 5U || memcmp(name, "route", 5U)) return -KERNEL_ENOENT;
        *inode = PROC_NET_ROUTE_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (parent == PROC_SYSVIPC_INODE) {
        if (length != 3U) return -KERNEL_ENOENT;
        if (!memcmp(name, "shm", 3U)) *inode = PROC_SYSVIPC_SHM_INODE;
        else if (!memcmp(name, "sem", 3U)) *inode = PROC_SYSVIPC_SEM_INODE;
        else if (!memcmp(name, "msg", 3U)) *inode = PROC_SYSVIPC_MSG_INODE;
        else return -KERNEL_ENOENT;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (proc_net_control_directory(parent)) return proc_net_control_lookup(parent,name,length,inode,mode);
    if (parent == PROC_SYS_INODE) {
        if (length==6U && !memcmp(name,"kernel",6U)) *inode=PROC_KERNEL_INODE;
        else if (length==4U && !memcmp(name,"user",4U)) *inode=PROC_SYS_USER_INODE;
        else if (length==2U && !memcmp(name,"fs",2U)) *inode=PROC_FS_INODE;
        else if (length==2U && !memcmp(name,"vm",2U)) *inode=PROC_VM_INODE;
        else if (length==3U && !memcmp(name,"net",3U)) *inode=PROC_SYS_NET_INODE;
#if defined(BOAROS_ARCH_AARCH64)
        else if (length == 3 && !memcmp(name, "abi", 3)) *inode = PROC_ABI_INODE;
#endif
        else return -KERNEL_ENOENT;
        *mode = KERNEL_VFS_S_IFDIR | 0555U;
        return 0;
    }
#if defined(BOAROS_ARCH_AARCH64)
    if (parent == PROC_ABI_INODE) {
        for (unsigned i = 2; i < sizeof(proc_abi_entries) / sizeof(proc_abi_entries[0]); ++i) {
            const struct proc_abi_entry *entry = &proc_abi_entries[i];
            if (length == strlen(entry->name) && !memcmp(name, entry->name, length) &&
                (!entry->max_vl || entry->max_vl())) {
                *inode = entry->inode;
                *mode = KERNEL_VFS_S_IFREG | 0644U;
                return 0;
            }
        }
        return -KERNEL_ENOENT;
    }
#endif
    if (parent==PROC_MQUEUE_INODE) {
        for (unsigned i=0;i<PROC_MQUEUE_LIMIT_COUNT;i++) {
            const char *key=proc_mqueue_limit_names[i];
            if (strlen(key)!=length || memcmp(name,key,length)) continue;
            *inode=PROC_MQUEUE_FIRST_INODE+i;
            *mode=KERNEL_VFS_S_IFREG|0644U;
            return 0;
        }
        return -KERNEL_ENOENT;
    }
    if (parent==PROC_FAN_INODE || parent==PROC_SYS_USER_INODE) {
        bool local=parent==PROC_SYS_USER_INODE;
        const char *const *names=local ? fan_user_names : fan_global_names;
        for (unsigned i=0;i<(local ? 2U : 3U);i++) {
            if (strlen(names[i])!=length || memcmp(names[i],name,length)) continue;
            *inode=(local ? PROC_USER_FAN_FIRST : PROC_FAN_FIRST)+i;
            *mode=KERNEL_VFS_S_IFREG|0644U;
            return 0;
        }
        return -KERNEL_ENOENT;
    }
    if (parent==PROC_FS_INODE) {
        if (length==8 && !memcmp(name,"fanotify",8)) {
            *inode=PROC_FAN_INODE;
            *mode=KERNEL_VFS_S_IFDIR|0555U;
            return 0;
        }
        if (length==6 && !memcmp(name,"mqueue",6)) {
            *inode=PROC_MQUEUE_INODE;
            *mode=KERNEL_VFS_S_IFDIR|0555U;
            return 0;
        }
        if (length==7 && !memcmp(name,"inotify",7)) {
            *inode=PROC_INOTIFY_INODE;
            *mode=KERNEL_VFS_S_IFDIR|0555U;
            return 0;
        }
        if (length==6 && !memcmp(name,"aio-nr",6)) *inode=PROC_AIO_NR_INODE;
        else if (length==10 && !memcmp(name,"aio-max-nr",10)) *inode=PROC_AIO_MAX_NR_INODE;
        else if (length==16 && !memcmp(name,"lease-break-time",16)) *inode=PROC_LEASE_BREAK_TIME_INODE;
        else if (length==13 && !memcmp(name,"pipe-max-size",13)) *inode=PROC_PIPE_MAX_SIZE_INODE;
        else if (length==20 && !memcmp(name,"pipe-user-pages-soft",20)) *inode=PROC_PIPE_SOFT_INODE;
        else if (length==20 && !memcmp(name,"pipe-user-pages-hard",20)) *inode=PROC_PIPE_HARD_INODE;
        else return -KERNEL_ENOENT;
        *mode=KERNEL_VFS_S_IFREG|(*inode==PROC_AIO_NR_INODE?0444U:0644U);
        return 0;
    }
    if (parent==PROC_VM_INODE) {
        if (length==12U && !memcmp(name,"nr_hugepages",12U)) *inode=PROC_NR_HUGEPAGES_INODE;
        else if (length==23U && !memcmp(name,"nr_overcommit_hugepages",23U)) *inode=PROC_OVERCOMMIT_HUGE_INODE;
        else if (length==11U && !memcmp(name,"drop_caches",11U)) *inode=PROC_DROP_CACHES_INODE;
        else if (length==14U && !memcmp(name,"compact_memory",14U)) *inode=PROC_COMPACT_MEMORY_INODE;
        else if (length==15U && !memcmp(name,"min_free_kbytes",15U)) *inode=PROC_MIN_FREE_INODE;
        else if (length==17U && !memcmp(name,"overcommit_memory",17U)) *inode=PROC_OVERCOMMIT_MEMORY_INODE;
        else if (length==18U && !memcmp(name,"vfs_cache_pressure",18U)) *inode=PROC_CACHE_PRESSURE_INODE;
        else return -KERNEL_ENOENT;
        *mode=KERNEL_VFS_S_IFREG|(proc_vm_trigger(*inode) ? 0200U : proc_vm_readonly(*inode)?0444U:0644U);
        return 0;
    }
    if (parent == PROC_KEYS_INODE || parent == PROC_INOTIFY_INODE) {
        int keys = parent == PROC_KEYS_INODE;
        unsigned count = keys ? KERNEL_KEY_QUOTA_COUNT : KERNEL_INOTIFY_LIMIT_COUNT;
        for (unsigned i = 0; i < count; i++) {
            const char *entry = keys ? proc_key_quota_names[i] : proc_inotify_limit_names[i];
            if (length == strlen(entry) && !memcmp(name, entry, length)) {
                *inode = (keys ? PROC_KEY_QUOTA_FIRST_INODE : PROC_INOTIFY_LIMIT_FIRST_INODE) + i;
                *mode = KERNEL_VFS_S_IFREG | 0644U;
                return 0;
            }
        }
        return -KERNEL_ENOENT;
    }
    if (parent == PROC_KERNEL_INODE) {
        if (length == 4U && !memcmp(name, "keys", 4U)) {
            *inode = PROC_KEYS_INODE;
            *mode = KERNEL_VFS_S_IFDIR | 0555U;
            return 0;
        }
        for (unsigned i = 0; i < PROC_KERNEL_LIMIT_COUNT; i++) {
            const struct proc_root_entry *entry = &proc_kernel_limits[i];
            if (length == strlen(entry->name) && !memcmp(name, entry->name, length)) {
                *inode = entry->inode;
                *mode = KERNEL_VFS_S_IFREG | 0644U;
                return 0;
            }
        }
        if (length == 18U && !memcmp(name, "sched_rt_period_us", 18U))
            *inode = PROC_RT_PERIOD_INODE;
        else if (length == 19U && !memcmp(name, "sched_rt_runtime_us", 19U))
            *inode = PROC_RT_RUNTIME_INODE;
        else if (length == 21U && !memcmp(name, "sched_rr_timeslice_ms", 21U))
            *inode = PROC_RR_TIMESLICE_INODE;
        else if (length == 7U && !memcmp(name, "pid_max", 7U))
            *inode = PROC_PID_MAX_INODE;
        else if (length == 11U && !memcmp(name, "threads-max", 11U))
            *inode = PROC_THREADS_MAX_INODE;
        else if(length==25U && !memcmp(name,"unprivileged_bpf_disabled",25U))
            *inode=PROC_UNPRIVILEGED_BPF_INODE;
        else if (length==7 && !memcmp(name,"tainted",7))
            *inode=PROC_TAINTED_INODE;
        else if (length == 8U && !memcmp(name, "hostname", 8U))
            *inode = PROC_HOSTNAME_INODE;
        else if (length == 10U && !memcmp(name, "domainname", 10U))
            *inode = PROC_DOMAINNAME_INODE;
        else return -KERNEL_ENOENT;
        *mode = KERNEL_VFS_S_IFREG |
            (*inode == PROC_PID_MAX_INODE || *inode == PROC_THREADS_MAX_INODE ? 0444U : 0644U);
        return 0;
    }
    if (parent != PROC_ROOT_INODE) {
        uint8_t parent_kind = proc_inode_kind(parent);
        if (parent_kind != PROC_PID_DIR_KIND &&
            parent_kind != PROC_PID_FD_DIR_KIND &&
            parent_kind != PROC_PID_FDINFO_DIR_KIND &&
            parent_kind != PROC_PID_NS_DIR_KIND &&
            parent_kind != PROC_TASK_DIR_KIND && parent_kind != PROC_TID_DIR_KIND)
            return -KERNEL_ENOTDIR;
        uint64_t identity;
        kernel_pid_t pid = proc_inode_pid(parent);
        if (proc_inode_identity_current(parent, &identity) ||
            identity != proc_inode_identity(parent)) {
            /* Linux线程目录由lookup报告缺失，进程目录先走PID权限检查。 */
            return parent_kind == PROC_TID_DIR_KIND ? -KERNEL_ENOENT : -KERNEL_ESRCH;
        }
        if (parent_kind == PROC_PID_NS_DIR_KIND) {
            if(length!=3U && !(length==4U && !memcmp(name,"user",4)) &&
                !(length==6U && !memcmp(name,"cgroup",6)) &&
                !(length==16U && !memcmp(name,"pid_for_children",16)))return -KERNEL_ENOENT;
            uint8_t kind=length==16U ? PROC_PID_CHILDREN_NS_KIND :length==4U ? PROC_PID_USER_NS_KIND :
                length==6U ? PROC_PID_CGROUP_NS_KIND : !memcmp(name,"mnt",3) ? PROC_PID_MNT_NS_KIND :
                !memcmp(name,"uts",3) ? PROC_PID_UTS_NS_KIND :
                !memcmp(name,"ipc",3) ? PROC_PID_IPC_NS_KIND :
                !memcmp(name,"net",3) ? PROC_PID_NET_NS_KIND :
                !memcmp(name,"pid",3) ? PROC_PID_PID_NS_KIND : 0;
            if(!kind)return -KERNEL_ENOENT;
            *inode=proc_pid_inode(pid,identity,kind)|
                (parent & (UINT64_C(1)<<16U));
            *mode=proc_kind_mode(kind);
            return 0;
        }
        if (parent_kind == PROC_TASK_DIR_KIND) {
            kernel_pid_t tid;
            uint64_t thread_identity;
            if (proc_parse_pid(name, length, &tid) ||
                kernel_proc_view_lookup(((struct procfs_mount *)instance->backend_data)->pid_view,
                    tid, pid, identity, 1, &tid, &thread_identity))
                return -KERNEL_ENOENT;
            *inode = proc_pid_inode(tid, thread_identity, PROC_TID_DIR_KIND);
            *mode = proc_kind_mode(PROC_TID_DIR_KIND);
            return 0;
        }
        if (parent_kind == PROC_TID_DIR_KIND) {
            uint8_t kind = length == 4U && !memcmp(name, "stat", length)
                ? PROC_TID_STAT_KIND : length == 6U && !memcmp(name, "status", length)
                ? PROC_TID_STATUS_KIND : length == 3U && !memcmp(name, "exe", length)
                ? PROC_PID_EXE_KIND : length == 3U && !memcmp(name, "cwd", length)
                ? PROC_PID_CWD_KIND : length == 4U && !memcmp(name, "root", length)
                ? PROC_PID_ROOT_KIND : length == 4U && !memcmp(name, "maps", length)
                ? PROC_PID_MAPS_KIND : length == 5U && !memcmp(name, "smaps", length)
                ? PROC_PID_SMAPS_KIND : length == 2U && !memcmp(name, "fd", length)
                ? PROC_PID_FD_DIR_KIND : length == 6U && !memcmp(name, "fdinfo", length)
                ? PROC_PID_FDINFO_DIR_KIND : length == 2U && !memcmp(name,"ns",length)
                ? PROC_PID_NS_DIR_KIND : length == 6U && !memcmp(name,"mounts",length)
                ? PROC_PID_MOUNTS_KIND : length==9U && !memcmp(name,"mountinfo",length)
                ? PROC_PID_MOUNTINFO_KIND : length == 4U && !memcmp(name,"comm",length)
                ? PROC_TID_COMM_KIND : length == 6U && !memcmp(name,"cgroup",length)
                ? PROC_TID_CGROUP_KIND : length == 2U && !memcmp(name,"io",length)
                ? PROC_PID_IO_KIND : length == 7U && !memcmp(name,"pagemap",length)
                ? PROC_PID_PAGEMAP_KIND : length==13U && !memcmp(name,"oom_score_adj",length)
                ? PROC_PID_OOM_ADJ_KIND : proc_user_map_lookup(name,length);
            if (!kind) return -KERNEL_ENOENT;
            if (kind != PROC_TID_STAT_KIND && kind != PROC_TID_STATUS_KIND && kind != PROC_TID_COMM_KIND && kind != PROC_TID_CGROUP_KIND &&
                kernel_proc_thread_resources_live(pid, identity))
                return -KERNEL_ENOENT;
            *inode = kind == PROC_TID_STAT_KIND || kind == PROC_TID_STATUS_KIND || kind == PROC_TID_COMM_KIND || kind == PROC_TID_CGROUP_KIND
                ? proc_pid_inode(pid, identity, kind)
                : proc_thread_resource_inode(pid, identity, kind, 0);
            *mode = proc_kind_mode(kind);
            return 0;
        }
        if (parent_kind == PROC_PID_FD_DIR_KIND || parent_kind==PROC_PID_FDINFO_DIR_KIND) {
            int requested, found;
            if (proc_parse_fd(name, length, &requested) ||
                kernel_proc_next_fd(pid, proc_resource_identity(parent), requested - 1, &found) ||
                found != requested) return -KERNEL_ENOENT;
            uint8_t leaf = parent_kind == PROC_PID_FD_DIR_KIND ? PROC_PID_FD_LINK_KIND : PROC_PID_FDINFO_KIND;
            *inode = proc_inode_is_thread(parent)
                ? proc_thread_resource_inode(pid, identity, leaf, (uint16_t)requested)
                : proc_pid_inode_fd(pid, identity, leaf, (uint16_t)requested);
            *mode = proc_kind_mode(parent_kind==PROC_PID_FD_DIR_KIND?PROC_PID_FD_LINK_KIND:PROC_PID_FDINFO_KIND);
            return 0;
        }
        uint8_t kind;
        if (length == 3U && !memcmp(name, "exe", length))
            kind = PROC_PID_EXE_KIND;
        else if (length == 3U && !memcmp(name, "cwd", length))
            kind = PROC_PID_CWD_KIND;
        else if (length == 4U && !memcmp(name, "root", length))
            kind = PROC_PID_ROOT_KIND;
        else if (length == 6U && !memcmp(name, "mounts", length))
            kind = PROC_PID_MOUNTS_KIND;
        else if(length==9U && !memcmp(name,"mountinfo",length))
            kind=PROC_PID_MOUNTINFO_KIND;
        else if (length == 4U && !memcmp(name, "stat", length))
            kind = PROC_PID_STAT_KIND;
        else if (length == 6U && !memcmp(name, "status", length))
            kind = PROC_PID_STATUS_KIND;
        else if (length == 2U && !memcmp(name,"io",length))
            kind = PROC_PID_IO_KIND;
        else if (length == 7U && !memcmp(name,"pagemap",length))
            kind = PROC_PID_PAGEMAP_KIND;
        else if (length == 13U && !memcmp(name, "timerslack_ns", length))
            kind = PROC_PID_TIMERSLACK_KIND;
        else if (length == 13U && !memcmp(name,"oom_score_adj",length))
            kind = PROC_PID_OOM_ADJ_KIND;
        else if (length == 15U && !memcmp(name, "coredump_filter", length))
            kind = PROC_PID_FILTER_KIND;
        else if (length == 6U && !memcmp(name, "cgroup", length))
            kind = PROC_PID_CGROUP_KIND;
        else if (length == 4U && !memcmp(name, "comm", length))
            kind = PROC_PID_COMM_KIND;
        else if (length == 4U && !memcmp(name, "maps", length))
            kind = PROC_PID_MAPS_KIND;
        else if (length == 5U && !memcmp(name, "smaps", length))
            kind = PROC_PID_SMAPS_KIND;
        else if (length == 4U && !memcmp(name, "task", length))
            kind = PROC_TASK_DIR_KIND;
        else if (length == 2U && !memcmp(name, "fd", length))
            kind = PROC_PID_FD_DIR_KIND;
        else if (length == 6U && !memcmp(name,"fdinfo",length))
            kind = PROC_PID_FDINFO_DIR_KIND;
        else if (length == 2U && !memcmp(name,"ns",length))
            kind = PROC_PID_NS_DIR_KIND;
        else if (!(kind=proc_user_map_lookup(name,length))) return -KERNEL_ENOENT;
        *inode = proc_pid_inode(pid, identity, kind);
        *mode = proc_kind_mode(kind);
        return 0;
    }
#if BOAROS_COST_DIAGNOSTICS
    if (length == 16U && !memcmp(name,"boaros_mem_stats",length)) {
        *inode=PROC_MEMORY_STATS_INODE;*mode=KERNEL_VFS_S_IFREG|0444U;return 0;
    }
    if (length == 16U && !memcmp(name,"boaros_net_stats",length)) {
        *inode=PROC_NETWORK_STATS_INODE;*mode=KERNEL_VFS_S_IFREG|0444U;return 0;
    }
    if ((length == 11U && !memcmp(name, "boaros_cost", length)) ||
        (length == 19U && !memcmp(name, "boaros_cost_control", length))) {
        *inode = length == 11U ? PROC_COST_INODE : PROC_COST_CONTROL_INODE;
        *mode = KERNEL_VFS_S_IFREG | (length == 11U ? 0444U : 0200U);
        return 0;
    }
#endif
    if (length == 7U && !memcmp(name, "sysvipc", length)) {
        *inode = PROC_SYSVIPC_INODE;
        *mode = KERNEL_VFS_S_IFDIR | 0555U;
        return 0;
    }
    if (length == 3U && !memcmp(name, "net", length)) {
        *inode = PROC_NET_INODE;
        *mode = KERNEL_VFS_S_IFDIR | 0555U;
        return 0;
    }
    if (length == 3U && !memcmp(name, "sys", length)) {
        *inode = PROC_SYS_INODE;
        *mode = KERNEL_VFS_S_IFDIR | 0555U;
        return 0;
    }
    if (length == 7U && !memcmp(name, "version", length)) {
        *inode = PROC_VERSION_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
#ifdef BOAROS_PROC_CONFIG
    if (length == 9U && !memcmp(name, "config.gz", length)) {
        *inode = PROC_CONFIG_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
#endif
    if (length==5 && !memcmp(name,"swaps",5)) {
        *inode=PROC_SWAPS_INODE;
        *mode=KERNEL_VFS_S_IFREG|0444U;
        return 0;
    }
    if (length == 7U && !memcmp(name, "meminfo", length)) {
        *inode = PROC_MEMINFO_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (length == 7U && !memcmp(name, "cpuinfo", length)) {
        *inode = PROC_CPUINFO_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (length == 9U && !memcmp(name, "key-users", length)) {
        *inode = PROC_KEY_USERS_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (length == 4U && !memcmp(name, "stat", length)) {
        *inode = PROC_STAT_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (length == 9U && !memcmp(name, "diskstats", length)) {
        *inode = PROC_DISKSTATS_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (length==11U && !memcmp(name,"filesystems",length)) {
        *inode=PROC_FILESYSTEMS_INODE;
        *mode=KERNEL_VFS_S_IFREG|0444U;
        return 0;
    }
    if (length == 10U && !memcmp(name,"kpageflags",length)) {
        *inode=PROC_KPAGEFLAGS_INODE;
        *mode=KERNEL_VFS_S_IFREG | 0400U;
        return 0;
    }
    if (length == 6U && !memcmp(name, "uptime", length)) {
        *inode = PROC_UPTIME_INODE;
        *mode = KERNEL_VFS_S_IFREG | 0444U;
        return 0;
    }
    if (length == 11U && !memcmp(name, "thread-self", length)) {
        *inode = PROC_THREAD_SELF_INODE;
        *mode = KERNEL_VFS_S_IFLNK | 0777U;
        return 0;
    }
    if (length == 4U && !memcmp(name, "self", length)) {
        *inode = PROC_SELF_INODE;
        *mode = KERNEL_VFS_S_IFLNK | 0777U;
        return 0;
    }
    if (length == 6U && !memcmp(name, "mounts", length)) {
        *inode = PROC_MOUNTS_INODE;
        *mode = KERNEL_VFS_S_IFLNK | 0777U;
        return 0;
    }
    kernel_pid_t pid;
    if (proc_parse_pid(name, length, &pid)) return -KERNEL_ENOENT;
    uint64_t identity = 0U;
    if (kernel_proc_view_lookup(((struct procfs_mount *)instance->backend_data)->pid_view,
            pid, 0, 0, 0, &pid, &identity))
        return -KERNEL_ENOENT;
    if ((uint8_t)(policy>>PROC_HIDE_SHIFT)==4 && proc_visibility(policy,pid,identity,0,2))
        return -KERNEL_ENOENT;
    *inode = proc_pid_inode((kernel_pid_t)pid, identity,
                            PROC_PID_DIR_KIND);
    *mode = KERNEL_VFS_S_IFDIR | 0555U;
    return 0;
}

static int proc_close_node(struct kernel_vfs_node *node)
{
    if(node->backend_data) {
        kernel_task_identity_put(node->backend_data);
        node->backend_data=0;
    }
    return 0;
}

static int proc_open(struct kernel_vfs_mount *mount, const char *path,
                     uint64_t inode, uint32_t mode,
                     struct kernel_vfs_file *file)
{
    struct kernel_vfs_instance *instance = mount->private_data;
    struct kernel_vfs_node *node = 0;
    (void)path;
    if ((inode != PROC_ROOT_INODE && inode != PROC_SWAPS_INODE && inode != PROC_MEMINFO_INODE && inode != PROC_CPUINFO_INODE &&
#ifdef BOAROS_PROC_CONFIG
         inode != PROC_CONFIG_INODE &&
#endif
         inode != PROC_KEY_USERS_INODE &&
         inode != PROC_STAT_INODE && inode != PROC_DISKSTATS_INODE &&
         inode != PROC_VERSION_INODE && inode != PROC_TAINTED_INODE &&
         inode != PROC_KPAGEFLAGS_INODE &&
         !proc_vm_trigger(inode) && inode != PROC_CACHE_PRESSURE_INODE && !proc_vm_readonly(inode) && inode != PROC_FILESYSTEMS_INODE &&
         inode != PROC_UPTIME_INODE && inode != PROC_SELF_INODE && inode != PROC_THREAD_SELF_INODE &&
         inode != PROC_MOUNTS_INODE && inode != PROC_SYS_INODE &&
         inode != PROC_FS_INODE && inode != PROC_AIO_NR_INODE && inode != PROC_AIO_MAX_NR_INODE &&
         inode != PROC_LEASE_BREAK_TIME_INODE && inode != PROC_PIPE_MAX_SIZE_INODE &&
         !proc_is_pipe_limit(inode) && inode != PROC_MQUEUE_INODE &&
         inode != PROC_KERNEL_INODE && inode != PROC_VM_INODE &&
         inode != PROC_ABI_INODE && !proc_abi_control(inode) &&
         inode != PROC_INOTIFY_INODE && !proc_is_inotify_limit(inode) &&
         inode != PROC_FAN_INODE && inode != PROC_SYS_USER_INODE && !proc_fan_limit(inode) &&
         inode != PROC_KEYS_INODE && !proc_is_key_quota(inode) && !proc_is_ipc_limit(inode) &&
         !proc_huge_limit(inode) && inode != PROC_RT_PERIOD_INODE &&
         inode != PROC_RT_RUNTIME_INODE && inode != PROC_RR_TIMESLICE_INODE && inode != PROC_PID_MAX_INODE &&
         inode != PROC_THREADS_MAX_INODE &&
         inode != PROC_UNPRIVILEGED_BPF_INODE &&
         inode != PROC_HOSTNAME_INODE && inode != PROC_DOMAINNAME_INODE &&
         inode != PROC_SYSVIPC_INODE && inode != PROC_SYSVIPC_SHM_INODE &&
         inode != PROC_SYSVIPC_SEM_INODE && inode != PROC_SYSVIPC_MSG_INODE &&
         inode != PROC_NET_INODE && inode != PROC_NET_ROUTE_INODE &&
         !proc_net_control_directory(inode) && !proc_net_control_value(inode) &&
#if BOAROS_COST_DIAGNOSTICS
         inode != PROC_COST_INODE && inode != PROC_COST_CONTROL_INODE &&
         inode != PROC_NETWORK_STATS_INODE && inode != PROC_MEMORY_STATS_INODE &&
#endif
         (proc_inode_kind(inode) != PROC_PID_DIR_KIND &&
          proc_inode_kind(inode) != PROC_PID_EXE_KIND &&
          proc_inode_kind(inode) != PROC_PID_CWD_KIND &&
          proc_inode_kind(inode) != PROC_PID_ROOT_KIND &&
          proc_inode_kind(inode) != PROC_PID_MOUNTS_KIND &&
          proc_inode_kind(inode) != PROC_PID_MOUNTINFO_KIND &&
          proc_inode_kind(inode) != PROC_PID_STAT_KIND &&
          proc_inode_kind(inode) != PROC_PID_STATUS_KIND &&
          proc_inode_kind(inode) != PROC_PID_IO_KIND &&
          proc_inode_kind(inode) != PROC_PID_PAGEMAP_KIND &&
          proc_inode_kind(inode) != PROC_PID_FD_DIR_KIND &&
          proc_inode_kind(inode) != PROC_PID_FD_LINK_KIND &&
          proc_inode_kind(inode) != PROC_TASK_DIR_KIND &&
          proc_inode_kind(inode) != PROC_TID_DIR_KIND &&
          proc_inode_kind(inode) != PROC_TID_STAT_KIND &&
          proc_inode_kind(inode) != PROC_TID_STATUS_KIND &&
          proc_inode_kind(inode) != PROC_PID_TIMERSLACK_KIND &&
          proc_inode_kind(inode) != PROC_PID_OOM_ADJ_KIND &&
          proc_inode_kind(inode) != PROC_PID_FILTER_KIND &&
          proc_inode_kind(inode) != PROC_PID_CGROUP_KIND &&
          proc_inode_kind(inode) != PROC_TID_CGROUP_KIND &&
          proc_inode_kind(inode) != PROC_PID_COMM_KIND &&
          proc_inode_kind(inode) != PROC_TID_COMM_KIND &&
          proc_inode_kind(inode) != PROC_PID_MAPS_KIND &&
          proc_inode_kind(inode) != PROC_PID_SMAPS_KIND &&
          proc_inode_kind(inode) != PROC_PID_FDINFO_DIR_KIND &&
          proc_inode_kind(inode) != PROC_PID_NS_DIR_KIND &&
          !proc_user_map_kind(proc_inode_kind(inode)) &&
          !proc_namespace_type(proc_inode_kind(inode)) &&
          !(inode >= (UINT64_C(1)<<30U) && proc_inode_kind(inode)==PROC_PID_FDINFO_KIND))) ||
        ((inode == PROC_ROOT_INODE || inode == PROC_SYSVIPC_INODE || inode == PROC_NET_INODE ||
          inode == PROC_SYS_INODE || inode == PROC_KERNEL_INODE || inode == PROC_VM_INODE || inode == PROC_FS_INODE ||
          inode == PROC_FAN_INODE || inode == PROC_SYS_USER_INODE ||
          inode == PROC_MQUEUE_INODE || inode == PROC_INOTIFY_INODE || inode == PROC_KEYS_INODE || inode == PROC_ABI_INODE || proc_net_control_directory(inode)) &&
         (mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) ||
        ((inode == PROC_SELF_INODE || inode == PROC_THREAD_SELF_INODE || inode == PROC_MOUNTS_INODE) &&
         (mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFLNK) ||
        (inode >= (UINT64_C(1) << 30U) &&
         (mode & KERNEL_VFS_S_IFMT) !=
            (proc_kind_mode(proc_inode_kind(inode)) & KERNEL_VFS_S_IFMT)) ||
        ((inode == PROC_MEMINFO_INODE || inode==PROC_SWAPS_INODE || inode == PROC_CPUINFO_INODE ||
#ifdef BOAROS_PROC_CONFIG
          inode == PROC_CONFIG_INODE ||
#endif
          inode == PROC_KEY_USERS_INODE ||
          inode == PROC_STAT_INODE || inode == PROC_DISKSTATS_INODE ||
          inode == PROC_VERSION_INODE || inode == PROC_TAINTED_INODE ||
          inode == PROC_KPAGEFLAGS_INODE || inode == PROC_UPTIME_INODE ||
          proc_vm_trigger(inode) || inode == PROC_CACHE_PRESSURE_INODE || proc_vm_readonly(inode) || inode == PROC_FILESYSTEMS_INODE ||
          inode == PROC_AIO_NR_INODE || inode == PROC_AIO_MAX_NR_INODE ||
          inode == PROC_LEASE_BREAK_TIME_INODE || inode == PROC_PIPE_MAX_SIZE_INODE || proc_is_pipe_limit(inode) ||
          inode == PROC_PID_MAX_INODE || proc_huge_limit(inode) || inode == PROC_SYSVIPC_SHM_INODE ||
          inode == PROC_THREADS_MAX_INODE ||
          inode == PROC_SYSVIPC_SEM_INODE || inode == PROC_SYSVIPC_MSG_INODE ||
          inode == PROC_NET_ROUTE_INODE || inode == PROC_HOSTNAME_INODE ||
          inode == PROC_DOMAINNAME_INODE || proc_abi_control(inode) ||
          proc_fan_limit(inode) || proc_is_inotify_limit(inode) || proc_is_key_quota(inode) || proc_is_ipc_limit(inode) || proc_net_control_value(inode)) &&
         (mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFREG))
        return -KERNEL_EINVAL;
    if (inode >= (UINT64_C(1) << 30U)) {
        uint64_t identity;
        if (proc_inode_identity_current(inode, &identity) ||
            identity != proc_inode_identity(inode)) return -KERNEL_ENOENT;
        if (proc_inode_kind(inode) == PROC_PID_FD_LINK_KIND || proc_inode_kind(inode)==PROC_PID_FDINFO_KIND) {
            int found;
            int fd = proc_inode_fd(inode);
            if (kernel_proc_next_fd(proc_inode_pid(inode), proc_resource_identity(inode),
                                     fd - 1, &found) || found != fd)
                return -KERNEL_ENOENT;
        }
    }
    enum kernel_heap_status status = kernel_heap_allocate_zeroed(
        instance->heap, 1U, sizeof(*node), (void **)&node);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    node->generated_control = (inode == PROC_RT_PERIOD_INODE ||
                              inode == PROC_RT_RUNTIME_INODE || inode == PROC_RR_TIMESLICE_INODE ||
                              inode==PROC_UNPRIVILEGED_BPF_INODE || proc_huge_limit(inode) || inode==PROC_AIO_MAX_NR_INODE ||
                              inode==PROC_LEASE_BREAK_TIME_INODE || inode==PROC_PIPE_MAX_SIZE_INODE ||
                              proc_is_pipe_limit(inode) || inode == PROC_HOSTNAME_INODE || inode == PROC_DOMAINNAME_INODE ||
                              proc_abi_control(inode) ||
                              proc_fan_limit(inode) || proc_is_inotify_limit(inode) || proc_is_key_quota(inode) ||
                              proc_is_ipc_limit(inode) || proc_net_control_value(inode))
        ? KERNEL_VFS_CONTROL_READ | KERNEL_VFS_CONTROL_WRITE : 0;
    if (inode==PROC_AIO_NR_INODE || proc_vm_readonly(inode)) node->generated_control=KERNEL_VFS_CONTROL_READ;
    if (proc_user_map_kind(proc_inode_kind(inode)))
        node->generated_control=KERNEL_VFS_CONTROL_READ|KERNEL_VFS_CONTROL_WRITE;
    if (inode==PROC_TAINTED_INODE) node->generated_control=KERNEL_VFS_CONTROL_READ|KERNEL_VFS_CONTROL_WRITE;
    if (proc_vm_trigger(inode))
        node->generated_control=KERNEL_VFS_CONTROL_WRITE|KERNEL_VFS_CONTROL_SYSTEM;
    if (inode==PROC_CACHE_PRESSURE_INODE)
        node->generated_control=KERNEL_VFS_CONTROL_READ|KERNEL_VFS_CONTROL_WRITE;
    if (proc_inode_kind(inode) == PROC_PID_TIMERSLACK_KIND) {
        node->generated_control = KERNEL_VFS_CONTROL_READ | KERNEL_VFS_CONTROL_WRITE;
        node->control_write_prefix = PROC_TIMERSLACK_WRITE_MAX | KERNEL_VFS_CONTROL_PREFIX_POSITIONED;
    }
    if (proc_inode_kind(inode) == PROC_PID_FILTER_KIND ||
        proc_inode_kind(inode) == PROC_PID_OOM_ADJ_KIND) {
        node->generated_control = KERNEL_VFS_CONTROL_READ | KERNEL_VFS_CONTROL_WRITE;
        node->control_write_prefix = 34 | KERNEL_VFS_CONTROL_PREFIX_POSITIONED;
    }
    if (proc_inode_kind(inode) == PROC_PID_COMM_KIND || proc_inode_kind(inode) == PROC_TID_COMM_KIND) {
        node->generated_control = KERNEL_VFS_CONTROL_WRITE;
        node->control_write_prefix = 15;
    }
#if BOAROS_COST_DIAGNOSTICS
    if (inode == PROC_COST_CONTROL_INODE) node->generated_control = KERNEL_VFS_CONTROL_WRITE | KERNEL_VFS_CONTROL_READ;
    node->generated_diagnostic = inode == PROC_COST_INODE || inode == PROC_COST_CONTROL_INODE ||
                                 inode == PROC_NETWORK_STATS_INODE || inode == PROC_MEMORY_STATS_INODE;
#endif
    node->inode = inode;
    node->mode = mode;
    /* These snapshots use task, mount or accounting references for their
     * entire capture. Device diagnostics keep their own service context. */
    uint8_t kind = proc_inode_kind(inode);
    node->caller_snapshot = inode == PROC_FILESYSTEMS_INODE || inode == PROC_VERSION_INODE ||
        inode == PROC_UPTIME_INODE || inode == PROC_CPUINFO_INODE || inode == PROC_STAT_INODE ||
        inode == PROC_DISKSTATS_INODE || kind == PROC_PID_STAT_KIND || kind == PROC_PID_STATUS_KIND ||
        kind == PROC_TID_STAT_KIND || kind == PROC_TID_STATUS_KIND ||
        kind == PROC_PID_MOUNTS_KIND || kind == PROC_PID_MOUNTINFO_KIND ||
        kind == PROC_PID_COMM_KIND || kind == PROC_TID_COMM_KIND || kind == PROC_PID_IO_KIND;
    if(inode>=(UINT64_C(1)<<30U)) {
        int error=kernel_proc_inode_owner(proc_inode_pid(inode),proc_inode_identity(inode),
            proc_inode_is_thread(inode),mode,&node->uid,&node->gid);
        if(error){kernel_heap_release(instance->heap,node);return error;}
        if(proc_inode_kind(inode)==PROC_PID_DIR_KIND) {
            struct kernel_pid *owner=0;
            error=kernel_proc_process_identity_acquire(proc_inode_pid(inode),
                proc_inode_identity(inode),&owner);
            if(error){kernel_heap_release(instance->heap,node);return error;}
            node->backend_data=owner;
        }
    }
    return kernel_vfs_publish_node(mount, node, file, 0);
}

static int proc_permission(struct kernel_vfs_node *node,const struct kernel_credentials *cred,unsigned mask)
{
    if (node->inode>=(UINT64_C(1)<<30U)) {
        struct procfs_mount *proc=node->instance->backend_data;
        uint64_t policy=__atomic_load_n(&proc->policy,__ATOMIC_ACQUIRE);
        int error=proc_visibility(policy,proc_inode_pid(node->inode),proc_inode_identity(node->inode),
            proc_inode_is_thread(node->inode),1);
        if (error) return error;
    }
    if (proc_fan_limit(node->inode)) {
        bool writable=proc_fan_local(node->inode) ?
            kernel_userns_capable(cred,cred->user_namespace,KERNEL_CAP_SYS_RESOURCE) : cred->euid==0;
        return mask & ~(writable ? 6U : 4U) & 7U ? -KERNEL_EACCES : 0;
    }
    if (node->inode == PROC_HOSTNAME_INODE || node->inode == PROC_DOMAINNAME_INODE ||
        proc_huge_limit(node->inode) || node->inode == PROC_AIO_MAX_NR_INODE ||
        node->inode == PROC_AIO_NR_INODE || proc_vm_readonly(node->inode) || node->inode == PROC_CACHE_PRESSURE_INODE ||
        node->inode == PROC_LEASE_BREAK_TIME_INODE || node->inode == PROC_PIPE_MAX_SIZE_INODE ||
        proc_is_pipe_limit(node->inode) ||
        proc_vm_trigger(node->inode) || node->inode == PROC_TAINTED_INODE ||
        proc_abi_control(node->inode) ||
        proc_net_control_value(node->inode) ||
        proc_is_inotify_limit(node->inode) || proc_is_key_quota(node->inode) ||
        proc_is_ipc_limit(node->inode)) {
        /* sysctl table permissions use effective UID and grant no DAC bypass. */
        if (proc_is_ipc_limit(node->inode)) {
            struct kernel_namespace *owner=kernel_task_ipc_namespace()->user_owner;
            uint32_t root=kernel_userns_id_down(owner,0,0,1);
            unsigned granted=cred->euid==(root==UINT32_MAX?0:root) ? 6U : 4U;
            return mask & ~granted & 7U ? -KERNEL_EACCES : 0;
        }
        if (proc_vm_trigger(node->inode))
            return mask & ~(cred->euid==0 ? 2U : 0U) & 7U ? -KERNEL_EACCES : 0;
        if (proc_socket_buffer_value(node->inode) || proc_redirect_value(node->inode)) {
            unsigned shift=cred->euid==0 || kernel_credentials_capable(cred,KERNEL_CAP_NET_ADMIN) ? 6U : 0U;
            return mask & ~(node->mode>>shift) & 7U ? -KERNEL_EACCES : 0;
        }
        unsigned granted = cred->euid == 0 && node->inode != PROC_AIO_NR_INODE && !proc_vm_readonly(node->inode) ? 6U : 4U;
        return mask & ~granted & 7U ? -KERNEL_EACCES : 0;
    }
    if(node->inode>=(UINT64_C(1)<<30U) &&
        (proc_inode_kind(node->inode)==PROC_PID_FDINFO_DIR_KIND ||
         proc_inode_kind(node->inode)==PROC_PID_FDINFO_KIND)) {
        int error=kernel_proc_fdinfo_access(proc_inode_pid(node->inode),proc_resource_identity(node->inode));
        if(error)return error;
    }
    if (proc_inode_kind(node->inode) == PROC_TID_COMM_KIND && !(mask & 1U) &&
        kernel_proc_same_group(proc_inode_pid(node->inode), proc_inode_identity(node->inode), 1)) return 0;
    uint32_t uid=0,gid=0;
    if(node->inode>=(UINT64_C(1)<<30U)) {
        int result=kernel_proc_inode_owner(proc_inode_pid(node->inode),proc_inode_identity(node->inode),
            proc_inode_is_thread(node->inode),node->mode,&uid,&gid);
        if(result)return result;
    }
    int result=kernel_vfs_dac_permission(node->mode,uid,gid,mask,cred);
    /* 降权使proc FD目录属主回到root，调用线程仍可查询本组FD。
     * 链接访问还会核对实际对象，不改变stat展示的真实属主。 */
    if(result==-KERNEL_EACCES && proc_inode_kind(node->inode)==PROC_PID_FD_DIR_KIND &&
        kernel_proc_same_group(proc_inode_pid(node->inode),proc_inode_identity(node->inode),proc_inode_is_thread(node->inode)))return 0;
    return result;
}

static int proc_stat(const struct kernel_vfs_file *file,
                     struct kernel_vfs_stat *stat)
{
    uint64_t inode = kernel_vfs_file_inode(file);
    uint32_t mode = file->mode,uid=0,gid=0;
    if (inode >= (UINT64_C(1) << 30U)) {
        uint64_t identity;
        if (proc_inode_identity_current(inode, &identity) ||
            identity != proc_inode_identity(inode)) return -KERNEL_ENOENT;
        int visibility=proc_visibility(kernel_procfs_mount_policy(file->mount),
            proc_inode_pid(inode),identity,proc_inode_is_thread(inode),2);
        if (visibility) return visibility;
        if (proc_inode_kind(inode) == PROC_PID_FD_LINK_KIND) {
            int found;
            int fd = proc_inode_fd(inode);
            if (kernel_proc_next_fd(proc_inode_pid(inode), proc_resource_identity(inode),
                                     fd - 1, &found) || found != fd)
                return -KERNEL_ENOENT;
            int readable, writable;
            if (kernel_proc_fd_access_snapshot(proc_inode_pid(inode),
                proc_resource_identity(inode), fd, &readable, &writable)) return -KERNEL_ENOENT;
            mode = KERNEL_VFS_S_IFLNK |
                (readable ? 0500U : 0U) | (writable ? 0300U : 0U);
        }
    }
    if(inode>=(UINT64_C(1)<<30U)) {
        int error=kernel_proc_inode_owner(proc_inode_pid(inode),proc_inode_identity(inode),
            proc_inode_is_thread(inode),mode,&uid,&gid);
        if(error)return error;
    }
    *stat = (struct kernel_vfs_stat){
        .uid=uid,.gid=gid,
        .dev = ((struct kernel_vfs_instance *)file->mount->private_data)->backend_mount.id,
        .ino = inode,
        .mode = mode,
        .nlink = (mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR ? 2U : 1U,
        .blksize = BOAROS_PAGE_SIZE,
#ifdef BOAROS_PROC_CONFIG
        .size = inode == PROC_CONFIG_INODE ? sizeof(proc_config_gzip) : 0,
#endif
    };
    return 0;
}

static int proc_statfs(struct kernel_vfs_mount *mount,
                       struct kernel_vfs_statfs *stat)
{
    struct procfs_mount *proc = ((struct kernel_vfs_instance *)mount->private_data)->backend_data;
    *stat = (struct kernel_vfs_statfs){
        .type = PROC_SUPER_MAGIC,
        .block_size = BOAROS_PAGE_SIZE,
        .fsid = mount->id,
        .name_length = 255U,
        .flags = proc->instance.read_only ? 1U : 0U,
    };
    return 0;
}

static int proc_dir_entry(struct kernel_vfs_file *file, uint64_t position,
                          uint64_t *next_position, uint64_t *inode,
                          uint8_t *type, char *name, size_t name_size)
{
    /* EOF 不推进 cookie；有效项必须以正值返回。 */
    *next_position = position;
    uint64_t directory = kernel_vfs_file_inode(file);
    if (directory == PROC_NET_INODE) {
        const char *entries[] = {".", "..", "route"};
        if (position >= 3U) return 0;
        size_t length = strlen(entries[position]) + 1U;
        if (name_size < length) return -KERNEL_ERANGE;
        memcpy(name, entries[position], length);
        *next_position = position + 1U;
        *inode = position == 0 ? directory : position == 1 ? PROC_ROOT_INODE : PROC_NET_ROUTE_INODE;
        *type = position < 2 ? 4U : 8U;
        return 1;
    }
    if (directory == PROC_SYSVIPC_INODE) {
        static const char *const entries[] = {".", "..", "shm", "sem", "msg"};
        if (position >= sizeof(entries) / sizeof(entries[0])) return 0;
        size_t length = strlen(entries[position]) + 1U;
        if (name_size < length) return -KERNEL_ERANGE;
        memcpy(name, entries[position], length);
        *next_position = position + 1U;
        *inode = position == 0 ? directory : position == 1 ? PROC_ROOT_INODE :
            PROC_SYSVIPC_SHM_INODE + position - 2U;
        *type = position < 2U ? 4U : 8U;
        return 1;
    }
#if defined(BOAROS_ARCH_AARCH64)
    if (directory == PROC_ABI_INODE || (directory == PROC_SYS_INODE && position == 7)) {
        const struct proc_abi_entry abi_directory = {"abi", PROC_ABI_INODE, NULL};
        const struct proc_abi_entry *entry = &abi_directory;
        if (directory == PROC_ABI_INODE) {
            for (; position < sizeof(proc_abi_entries) / sizeof(proc_abi_entries[0]); ++position) {
                entry = &proc_abi_entries[position];
                if (!entry->max_vl || entry->max_vl()) break;
            }
            if (position >= sizeof(proc_abi_entries) / sizeof(proc_abi_entries[0])) return 0;
        }
        size_t length = strlen(entry->name) + 1U;
        if (name_size < length) return -KERNEL_ERANGE;
        memcpy(name, entry->name, length);
        *next_position = position + 1U;
        *inode = entry->inode;
        *type = directory == PROC_SYS_INODE || position < 2 ? 4U : 8U;
        return 1;
    }
#endif
    if (proc_net_control_directory(directory))
        return proc_net_control_readdir(directory,position,name,name_size,next_position,inode,type);
    if (directory==PROC_MQUEUE_INODE) {
        if (position>=2U+PROC_MQUEUE_LIMIT_COUNT) return 0;
        const char *key=position<2 ? (position?"..":".") : proc_mqueue_limit_names[position-2U];
        size_t length=strlen(key)+1;
        if (name_size<length) return -KERNEL_ERANGE;
        memcpy(name,key,length);
        *next_position=position+1;
        *inode=position<2 ? (position?PROC_FS_INODE:PROC_MQUEUE_INODE) :
            PROC_MQUEUE_FIRST_INODE+position-2U;
        *type=position<2 ? 4U : 8U;
        return 1;
    }
    if (directory==PROC_FAN_INODE || directory==PROC_SYS_USER_INODE) {
        bool local=directory==PROC_SYS_USER_INODE;
        if (position>=(local ? 4U : 5U)) return 0;
        const char *entry=position==0 ? "." : position==1 ? ".." :
            (local ? fan_user_names : fan_global_names)[position-2U];
        size_t bytes=strlen(entry)+1;
        if (bytes>name_size) return -KERNEL_ERANGE;
        memcpy(name,entry,bytes);
        *inode=position==0 ? directory : position==1 ? (local ? PROC_SYS_INODE : PROC_FS_INODE) :
            (local ? PROC_USER_FAN_FIRST : PROC_FAN_FIRST)+position-2U;
        *type=position<2 ? 4U : 8U;
        *next_position=position+1;
        return 1;
    }
    if (directory==PROC_VM_INODE || directory==PROC_FS_INODE || directory==PROC_SYS_INODE) {
        static const char *const sys[] = {".","..","kernel","vm","fs","net","user"};
        static const uint64_t sys_ids[] = {PROC_SYS_INODE,PROC_ROOT_INODE,PROC_KERNEL_INODE,PROC_VM_INODE,PROC_FS_INODE,PROC_SYS_NET_INODE,PROC_SYS_USER_INODE};
        static const char *const fs[] = {".","..","aio-nr","aio-max-nr","lease-break-time","pipe-max-size","inotify",
            "pipe-user-pages-soft","pipe-user-pages-hard","mqueue","fanotify"};
        static const uint64_t fs_ids[] = {PROC_FS_INODE,PROC_SYS_INODE,PROC_AIO_NR_INODE,PROC_AIO_MAX_NR_INODE,
            PROC_LEASE_BREAK_TIME_INODE,PROC_PIPE_MAX_SIZE_INODE,PROC_INOTIFY_INODE,
            PROC_PIPE_SOFT_INODE,PROC_PIPE_HARD_INODE,PROC_MQUEUE_INODE,PROC_FAN_INODE};
        static const char *const vm[] = {".","..","nr_hugepages","drop_caches","vfs_cache_pressure","min_free_kbytes",
            "compact_memory","nr_overcommit_hugepages","overcommit_memory"};
        static const uint64_t vm_ids[] = {PROC_VM_INODE,PROC_SYS_INODE,PROC_NR_HUGEPAGES_INODE,
            PROC_DROP_CACHES_INODE,PROC_CACHE_PRESSURE_INODE,PROC_MIN_FREE_INODE,PROC_COMPACT_MEMORY_INODE,
            PROC_OVERCOMMIT_HUGE_INODE,PROC_OVERCOMMIT_MEMORY_INODE};
        const char *const *entries=directory==PROC_SYS_INODE?sys:directory==PROC_FS_INODE?fs:vm;
        const uint64_t *ids=directory==PROC_SYS_INODE?sys_ids:directory==PROC_FS_INODE?fs_ids:vm_ids;
        const size_t entry_count=directory==PROC_SYS_INODE?sizeof(sys)/sizeof(sys[0]):
            directory==PROC_FS_INODE?sizeof(fs)/sizeof(fs[0]):sizeof(vm)/sizeof(vm[0]);
        if (position>=entry_count) return 0;
        size_t length=strlen(entries[position])+1;
        if (name_size<length) return -KERNEL_ERANGE;
        memcpy(name,entries[position],length); *next_position=position+1;
        *inode=ids[position];
        *type=position<2 || directory==PROC_SYS_INODE || *inode==PROC_INOTIFY_INODE ||
            *inode==PROC_MQUEUE_INODE || *inode==PROC_FAN_INODE ? 4U : 8U;
        return 1;
    }
    if (directory == PROC_KERNEL_INODE) {
        static const struct proc_root_entry entries[] = {
            {".", PROC_KERNEL_INODE, 4}, {"..", PROC_SYS_INODE, 4},
            {"sched_rt_period_us", PROC_RT_PERIOD_INODE, 8},
            {"sched_rt_runtime_us", PROC_RT_RUNTIME_INODE, 8},
            {"pid_max", PROC_PID_MAX_INODE, 8}, {"unprivileged_bpf_disabled", PROC_UNPRIVILEGED_BPF_INODE, 8},
            {"threads-max", PROC_THREADS_MAX_INODE, 8},
            {"tainted", PROC_TAINTED_INODE, 8},
            {"hostname", PROC_HOSTNAME_INODE, 8}, {"domainname", PROC_DOMAINNAME_INODE, 8},
            {"sched_rr_timeslice_ms", PROC_RR_TIMESLICE_INODE, 8}, {"keys", PROC_KEYS_INODE, 4},
        };
        const uint64_t fixed = sizeof(entries) / sizeof(entries[0]);
        if (position >= fixed + PROC_KERNEL_LIMIT_COUNT) return 0;
        const struct proc_root_entry *item = position < fixed ? &entries[position] : &proc_kernel_limits[position - fixed];
        const char *entry = item->name;
        size_t length = strlen(entry) + 1U;
        if (name_size < length) return -KERNEL_ERANGE;
        memcpy(name, entry, length);
        *next_position = position + 1U;
        *inode = item->inode;
        *type = item->type;
        return 1;
    }
    if (directory == PROC_KEYS_INODE || directory == PROC_INOTIFY_INODE) {
        int keys = directory == PROC_KEYS_INODE;
        if (position >= 2U + (keys ? KERNEL_KEY_QUOTA_COUNT : KERNEL_INOTIFY_LIMIT_COUNT)) return 0;
        const char *entry = position == 0 ? "." : position == 1 ? ".." :
            (keys ? proc_key_quota_names : proc_inotify_limit_names)[position - 2U];
        size_t length = strlen(entry) + 1U;
        if (name_size < length) return -KERNEL_ERANGE;
        memcpy(name, entry, length);
        *next_position = position + 1U;
        *inode = position == 0 ? directory : position == 1 ? (keys ? PROC_KERNEL_INODE : PROC_FS_INODE) :
            (keys ? PROC_KEY_QUOTA_FIRST_INODE : PROC_INOTIFY_LIMIT_FIRST_INODE) + position - 2U;
        *type = position < 2 ? 4U : 8U;
        return 1;
    }
    if (directory != PROC_ROOT_INODE &&
        proc_inode_kind(directory) != PROC_PID_DIR_KIND &&
        proc_inode_kind(directory) != PROC_PID_NS_DIR_KIND &&
        proc_inode_kind(directory) != PROC_PID_FD_DIR_KIND &&
        proc_inode_kind(directory) != PROC_PID_FDINFO_DIR_KIND &&
        proc_inode_kind(directory) != PROC_TASK_DIR_KIND &&
        proc_inode_kind(directory) != PROC_TID_DIR_KIND)
        return -KERNEL_ENOTDIR;
    if (directory != PROC_ROOT_INODE) {
        uint64_t identity;
        if (proc_inode_identity_current(directory, &identity) ||
            identity != proc_inode_identity(directory)) return -KERNEL_ENOENT;
        uint8_t kind = proc_inode_kind(directory);
        if (kind==PROC_PID_NS_DIR_KIND) {
            if (position>9U) return 0;
            uint8_t leaf=position==2 ? PROC_PID_MNT_NS_KIND :
                position==3 ? PROC_PID_UTS_NS_KIND : position==4 ? PROC_PID_IPC_NS_KIND :
                position==5 ? PROC_PID_PID_NS_KIND :
                position==6 ? PROC_PID_CHILDREN_NS_KIND : position==7 ? PROC_PID_NET_NS_KIND :
                position==8 ? PROC_PID_USER_NS_KIND : PROC_PID_CGROUP_NS_KIND;
            const char *entry=position==0?".":position==1?"..":proc_namespace_name(leaf);
            if (name_size<=strlen(entry)) return -KERNEL_ERANGE;
            strcpy(name,entry);
            *next_position=position+1;
            *type=position>=2U?10U:4U;
            *inode=position==0?directory:proc_pid_inode(proc_inode_pid(directory),identity,
                position>=2?leaf:
                proc_inode_is_thread(directory)?PROC_TID_DIR_KIND:PROC_PID_DIR_KIND);
            if (position>=2) *inode|=directory&(UINT64_C(1)<<16U);
            return 1;
        }
        if (kind == PROC_TASK_DIR_KIND || kind == PROC_TID_DIR_KIND) {
            if (kind == PROC_TASK_DIR_KIND && position >= 2U) {
                kernel_pid_t tid, number;
                uint64_t token;
                if (position - 2U >= INT32_MAX ||
                    kernel_proc_view_next(((struct procfs_mount *)((struct kernel_vfs_node *)file->private_data)->instance->backend_data)->pid_view,
                        (kernel_pid_t)(position - 2U), proc_inode_pid(directory), identity, 1,
                        &number, &tid, &token)) return 0;
                size_t length = decimal(name, (uint32_t)number);
                if (name_size <= length) return -KERNEL_ERANGE;
                name[length] = 0;
                *next_position = (uint32_t)number + 2U;
                *inode = proc_pid_inode(tid, token, PROC_TID_DIR_KIND);
                *type = 4U;
                return 1;
            }
            if (position > 18U) return 0;
            const char *entry = position == 0 ? "." : position == 1 ? ".." :
                position == 2 ? "stat" : position == 3 ? "status" :
                position == 4 ? "exe" : position == 5 ? "cwd" :
                position == 6 ? "root" : position == 7 ? "maps" :
                position == 8 ? "fd" : position==9?"fdinfo":position==10?"ns":position==11?"mounts":position==12?"mountinfo":position==13?"comm":position==14?"cgroup":position==15?"io":position==16?"pagemap":
                position==17?"oom_score_adj":"smaps";
            if (name_size <= strlen(entry)) return -KERNEL_ERANGE;
            strcpy(name, entry);
            *next_position = position + 1;
            *type = position < 2 || (position >= 8 && position<=10) ? 4U :
                    position >= 4 && position <= 6 ? 10U : 8U;
            if (!position) *inode = directory;
            else if (position == 1 && kind == PROC_TASK_DIR_KIND)
                *inode = proc_pid_inode(proc_inode_pid(directory), identity, PROC_PID_DIR_KIND);
            else if (position == 1) {
                kernel_pid_t tgid;
                uint64_t group_identity;
                int error = kernel_proc_thread_group(proc_inode_pid(directory), identity,
                    &tgid, &group_identity);
                if (error) return error;
                *inode = proc_pid_inode(tgid, group_identity, PROC_TASK_DIR_KIND);
            } else if (position < 4 || position == 13 || position == 14) *inode = proc_pid_inode(proc_inode_pid(directory), identity,
                position == 2 ? PROC_TID_STAT_KIND : position == 3 ? PROC_TID_STATUS_KIND : position == 13 ? PROC_TID_COMM_KIND : PROC_TID_CGROUP_KIND);
            else *inode = proc_thread_resource_inode(proc_inode_pid(directory), identity,
                position == 4 ? PROC_PID_EXE_KIND : position == 5 ? PROC_PID_CWD_KIND :
                position == 6 ? PROC_PID_ROOT_KIND : position == 7 ? PROC_PID_MAPS_KIND :
                position == 8 ? PROC_PID_FD_DIR_KIND : position==9?PROC_PID_FDINFO_DIR_KIND:
                position==10?PROC_PID_NS_DIR_KIND:position==11?PROC_PID_MOUNTS_KIND:
                position==12?PROC_PID_MOUNTINFO_KIND:position==15?PROC_PID_IO_KIND:position==16?PROC_PID_PAGEMAP_KIND:
                position==17?PROC_PID_OOM_ADJ_KIND:PROC_PID_SMAPS_KIND, 0);
            return 1;
        }
        if (proc_inode_kind(directory) == PROC_PID_FD_DIR_KIND ||
            proc_inode_kind(directory)==PROC_PID_FDINFO_DIR_KIND) {
            if (position >= 2U) {
                if (position > 1025U) return 0;
                int fd;
                if (kernel_proc_next_fd(proc_inode_pid(directory), proc_resource_identity(directory),
                                         (int)position - 3, &fd))
                    return 0;
                size_t length = decimal(name, (unsigned)fd);
                if (name_size <= length) return -KERNEL_ERANGE;
                name[length] = '\0';
                *next_position = (uint64_t)fd + 3U;
                uint8_t leaf = kind == PROC_PID_FD_DIR_KIND ? PROC_PID_FD_LINK_KIND : PROC_PID_FDINFO_KIND;
                *inode = proc_inode_is_thread(directory)
                    ? proc_thread_resource_inode(proc_inode_pid(directory), identity, leaf, (uint16_t)fd)
                    : proc_pid_inode_fd(proc_inode_pid(directory), identity, leaf, (uint16_t)fd);
                *type = proc_inode_kind(directory)==PROC_PID_FD_DIR_KIND?10U:8U;
                return 1;
            }
            const char *entry = position == 0U ? "." : "..";
            if (name_size < strlen(entry) + 1U) return -KERNEL_ERANGE;
            strcpy(name, entry);
            *next_position = position + 1U;
            *inode = position == 0U ? directory :
                proc_pid_inode(proc_inode_pid(directory), identity,
                    proc_inode_is_thread(directory) ? PROC_TID_DIR_KIND : PROC_PID_DIR_KIND);
            *type = 4U;
            return 1;
        }
        if (position > 24U) return 0;
        const char *entry = position == 0U ? "." :
                            position == 1U ? ".." :
                            position == 2U ? "exe" :
                            position == 3U ? "cwd" :
                            position == 4U ? "root" :
                            position == 5U ? "mounts" :
                            position == 6U ? "stat" :
                            position == 7U ? "status" : position == 8U ? "fd" :
                            position == 9U ? "task" : position==10U?"maps":position==11U?"fdinfo":position==12U?"ns":position==13U?"mountinfo":position==14U?"comm":position==15U?"cgroup":position==16U?"coredump_filter":position==17U?"io":position==18U?"pagemap":position==19U?"timerslack_ns":position==20U?"uid_map":position==21U?"gid_map":position==22U?"setgroups":
                            position==23U?"oom_score_adj":"smaps";
        if (name_size < strlen(entry) + 1U) return -KERNEL_ERANGE;
        strcpy(name, entry);
        *next_position = position + 1U;
        *inode = position == 0U ? directory :
                 position == 1U ? PROC_ROOT_INODE :
                 proc_pid_inode(proc_inode_pid(directory), identity,
                     position == 2U ? PROC_PID_EXE_KIND :
                     position == 3U ? PROC_PID_CWD_KIND :
                     position == 4U ? PROC_PID_ROOT_KIND :
                     position == 5U ? PROC_PID_MOUNTS_KIND :
                     position == 6U ? PROC_PID_STAT_KIND :
                     position == 7U ? PROC_PID_STATUS_KIND :
                     position == 8U ? PROC_PID_FD_DIR_KIND :
                     position == 9U ? PROC_TASK_DIR_KIND : position==10U?PROC_PID_MAPS_KIND:
                     position==11U?PROC_PID_FDINFO_DIR_KIND:position==12U?PROC_PID_NS_DIR_KIND:position==13U?PROC_PID_MOUNTINFO_KIND:position==14U?PROC_PID_COMM_KIND:position==15U?PROC_PID_CGROUP_KIND:position==16U?PROC_PID_FILTER_KIND:position==17U?PROC_PID_IO_KIND:
                     position==18U?PROC_PID_PAGEMAP_KIND:position==19U?PROC_PID_TIMERSLACK_KIND:
                     position==20U?PROC_PID_UID_MAP_KIND:position==21U?PROC_PID_GID_MAP_KIND:position==22U?PROC_PID_SETGROUPS_KIND:
                     position==23U?PROC_PID_OOM_ADJ_KIND:PROC_PID_SMAPS_KIND);
        *type = position < 2U || position == 8U || position == 9U || position==11U || position==12U ? 4U :
                position >= 5U ? 8U : 10U;
        return 1;
    }
    uint64_t policy=kernel_procfs_mount_policy(file->mount);
    if (policy&KERNEL_PROC_MOUNT_PIDONLY) {
        while (position<PROC_ROOT_STATIC_COUNT && position>=2 &&
               proc_root_entries[position].inode!=PROC_SELF_INODE &&
               proc_root_entries[position].inode!=PROC_THREAD_SELF_INODE) position++;
    }
    if (position >= PROC_ROOT_STATIC_COUNT) {
        uint64_t cookie=position-PROC_ROOT_STATIC_COUNT;
        kernel_pid_t pid, number;
        uint64_t identity;
        do {
            if (cookie>=INT32_MAX ||
                kernel_proc_view_next(((struct procfs_mount *)((struct kernel_vfs_node *)file->private_data)->instance->backend_data)->pid_view,
                    (kernel_pid_t)cookie,0,0,0,&number,&pid,&identity)) return 0;
            cookie=(uint32_t)number;
        } while (proc_visibility(policy,pid,identity,0,2));
        size_t length = decimal(name, (uint32_t)number);
        if (name_size <= length) return -KERNEL_ERANGE;
        name[length] = '\0';
        *next_position = PROC_ROOT_STATIC_COUNT + (uint32_t)number;
        *inode = proc_pid_inode(pid, identity, PROC_PID_DIR_KIND);
        *type = 4U;
        return 1;
    }
    const struct proc_root_entry *entry=&proc_root_entries[position];
    size_t length = strlen(entry->name) + 1U;
    if (name_size < length) return -KERNEL_ERANGE;
    memcpy(name, entry->name, length);
    *next_position = position + 1U;
    *inode = entry->inode;
    *type = entry->type;
    return 1;
}

static int proc_lookup_readlink(struct kernel_vfs_instance *instance, uint64_t directory,
                                const char *path, size_t length, uint64_t *inode)
{
    static const char prefix[] = "self/fd/";
    const size_t start = sizeof(prefix) - 1;
    int fd;
    if (directory != PROC_ROOT_INODE || length <= start ||
        memcmp(path, prefix, start) || proc_parse_fd(path + start, length - start, &fd))
        return -KERNEL_ENOTSUP;
    struct procfs_mount *proc = instance->backend_data;
    kernel_pid_t pid;
    uint64_t generation;
    if (kernel_proc_view_self_group(proc->pid_view, &pid, &generation))
        return -KERNEL_ENOTSUP;
    /* The caller's own PID directory is searchable and proc_permission()
     * allows same-group search of its fd directory even after a drop in IDs.
     * Rendering still resolves the descriptor against the live file table. */
    *inode = proc_pid_inode_fd(pid, generation, PROC_PID_FD_LINK_KIND, (uint16_t)fd);
    return 0;
}

static int proc_readlink_inode(struct kernel_vfs_instance *instance, uint64_t inode,
                               char *buffer, size_t size, size_t *count)
{
    if (!buffer || !count) return -KERNEL_EINVAL;
    if (inode == PROC_SELF_INODE || inode == PROC_THREAD_SELF_INODE) {
        kernel_pid_t tgid, tid;
        if (kernel_proc_view_self(((struct procfs_mount *)instance->backend_data)->pid_view,
            &tgid, &tid)) return -KERNEL_ENOENT;
        char digits[56];
        size_t length = decimal(digits, (uint32_t)tgid);
        if (inode == PROC_THREAD_SELF_INODE) {
            memcpy(digits + length, "/task/", 6U);
            length += 6U;
            length += decimal(digits + length, (uint32_t)tid);
        }
        if (length > size) length = size;
        memcpy(buffer, digits, length);
        *count = length;
        return 0;
    }
    if (inode == PROC_MOUNTS_INODE) {
        static const char target[] = "self/mounts";
        size_t length = sizeof(target) - 1U;
        if (length > size) length = size;
        memcpy(buffer, target, length);
        *count = length;
        return 0;
    }
    struct kernel_vfs_path *path = 0;
    uint8_t kind = proc_inode_kind(inode);
    if (proc_namespace_type(kind)) {
        struct kernel_namespace *ns=0;
        int error=kernel_proc_namespace_handle(proc_inode_pid(inode),
            proc_resource_identity(inode),proc_namespace_type(kind),&ns);
        if (error) return error;
        char text[32];const char *type_name=kind==PROC_PID_CHILDREN_NS_KIND?"pid":proc_namespace_name(kind);
        size_t length=strlen(type_name);
        memcpy(text,type_name,length);memcpy(text+length,":[",2);length+=2;
        length+=decimal(text+length,ns->id);
        kernel_namespace_put(ns);
        text[length++]=']';
        *count=length>size?size:length;
        memcpy(buffer,text,*count);
        return 0;
    }
    enum kernel_proc_path_kind path_kind = kind == PROC_PID_EXE_KIND
        ? KERNEL_PROC_PATH_EXE : kind == PROC_PID_CWD_KIND
        ? KERNEL_PROC_PATH_CWD : kind == PROC_PID_ROOT_KIND
        ? KERNEL_PROC_PATH_ROOT : 0;
    if (!path_kind && kind != PROC_PID_FD_LINK_KIND) return -KERNEL_EINVAL;
    int result;
    if (kind == PROC_PID_FD_LINK_KIND) {
        struct kernel_proc_fd_pseudo pseudo;
        result = kernel_proc_fd_link_snapshot(proc_inode_pid(inode),
            proc_resource_identity(inode), proc_inode_fd(inode), &path, &pseudo);
        if (result) return result;
        if (!path) {
            if(pseudo.kind==KERNEL_OPEN_FILE_KIND_MQUEUE || pseudo.kind==KERNEL_OPEN_FILE_KIND_BPF){
                size_t n=strlen(pseudo.name);if(n>size)n=size;
                memcpy(buffer,pseudo.name,n);*count=n;return 0;
            }
            const char *prefix;
            size_t prefix_length;
            uint64_t identity = pseudo.object_identity;
            enum kernel_open_file_kind file_kind = pseudo.kind;
            if (file_kind == KERNEL_OPEN_FILE_KIND_PIPE)
                prefix = "pipe:[";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_NAMESPACE)
                prefix = pseudo.name;
            else if (file_kind == KERNEL_OPEN_FILE_KIND_SOCKET)
                prefix = "socket:[";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_FS_CONTEXT)
                prefix = "anon_inode:[fscontext]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_EPOLL)
                prefix = "anon_inode:[eventpoll]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_INOTIFY)
                prefix = "anon_inode:inotify";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_FANOTIFY)
                prefix = "anon_inode:[fanotify]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_USERFAULTFD)
                prefix = "anon_inode:[userfaultfd]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_IO_URING)
                prefix = "anon_inode:[io_uring]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_SECRETMEM)
                prefix = "/secretmem (deleted)";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_EVENTFD)
                prefix = "anon_inode:[eventfd]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_TIMERFD)
                prefix = "anon_inode:[timerfd]";
            else if (file_kind == KERNEL_OPEN_FILE_KIND_SIGNALFD)
                prefix = "anon_inode:[signalfd]";
            else if (file_kind==KERNEL_OPEN_FILE_KIND_PIDFD)
                prefix="anon_inode:[pidfd]";
            else prefix = 0;
            int numbered = file_kind == KERNEL_OPEN_FILE_KIND_PIPE ||
                file_kind == KERNEL_OPEN_FILE_KIND_NAMESPACE || file_kind == KERNEL_OPEN_FILE_KIND_SOCKET;
            if (!prefix || (numbered && !identity)) result = -KERNEL_ENOENT;
            else {
                char display[64];
                prefix_length = strlen(prefix);
                memcpy(display, prefix, prefix_length);
                size_t length = prefix_length;
                if (numbered) {
                    length += decimal(display + length, identity);
                    display[length++] = ']';
                }
                if (length > size) length = size;
                memcpy(buffer, display, length);
                *count = length;
                result = 0;
            }
            return result;
        }
    } else result = kernel_proc_process_path_acquire(proc_inode_pid(inode),
        proc_resource_identity(inode), path_kind, 0, &path);
    if (result) return result;
    const struct kernel_fs_context *fs = 0;
    if (kernel_task_fs_context_borrow(kernel_task_current(), &fs) !=
        KERNEL_TASK_STATUS_OK) {
        result = -KERNEL_ENOENT;
        goto Finish;
    }
    char *text = buffer;
    if (size < KERNEL_FS_PATH_MAX) {
        enum kernel_heap_status allocation = kernel_heap_allocate(instance->heap,
            KERNEL_FS_PATH_MAX, (void **)&text);
        if (allocation != KERNEL_HEAP_STATUS_OK) {
            result = allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
            goto Finish;
        }
    }
    {
    struct kernel_fs_paths paths __attribute__((cleanup(kernel_fs_paths_release))) =
        kernel_fs_context_path_snapshot(fs, false);
    int mq_deleted=0;
    if(kernel_mqueue_fs_is_mount(kernel_vfs_path_mount(path))){
        struct kernel_vfs_stat stat;
        if(!kernel_vfs_path_stat(path,&stat))mq_deleted=!stat.nlink;
    }
    result = kernel_vfs_path_link_string(path, paths.root,
                                         text, KERNEL_FS_PATH_MAX);
    if (!result) {
        size_t length = strlen(text);
        /* A shared mqueue name may be removed through a different mount or
         * mq_unlink, independently of this mount-local cached path edge. */
        if(mq_deleted&&(length<10||strcmp(text+length-10," (deleted)"))){
            if(length+11>KERNEL_FS_PATH_MAX)result=-KERNEL_ENAMETOOLONG;
            else{memcpy(text+length," (deleted)",11);length+=10;}
        }
        if (!result) {
            if (length > size) length = size;
            if (text != buffer) memcpy(buffer, text, length);
            *count = length;
        }
    }
    if (text != buffer) kernel_heap_release(instance->heap, text);
    }
Finish:
    if (kernel_vfs_path_release(&path)) __builtin_trap();
    return result;
}

static int proc_readlink(struct kernel_vfs_node *node, char *buffer, size_t size, size_t *count)
{
    return proc_readlink_inode(node->instance, node->inode, buffer, size, count);
}

static int proc_follow_link(struct kernel_vfs_node *node, unsigned resolve,
                            struct kernel_vfs_path **owner)
{
    if (node->inode == PROC_SELF_INODE || node->inode == PROC_THREAD_SELF_INODE ||
        node->inode == PROC_MOUNTS_INODE) return -KERNEL_ENOTSUP;
    uint8_t kind = proc_inode_kind(node->inode);
    if (proc_namespace_type(kind)) {
        if (resolve & KERNEL_VFS_RESOLVE_NO_MAGICLINKS) return -KERNEL_ELOOP;
        if (resolve & (KERNEL_VFS_RESOLVE_SCOPED|KERNEL_VFS_RESOLVE_NO_XDEV)) return -KERNEL_EXDEV;
        return -KERNEL_ENOENT; /* Namespace object has no path inside the proc mount. */
    }
    enum kernel_proc_path_kind path_kind = kind == PROC_PID_EXE_KIND
        ? KERNEL_PROC_PATH_EXE : kind == PROC_PID_CWD_KIND
        ? KERNEL_PROC_PATH_CWD : kind == PROC_PID_ROOT_KIND
        ? KERNEL_PROC_PATH_ROOT : 0;
    int result;
    int pathless=0;
    if (kind == PROC_PID_FD_LINK_KIND) {
        struct kernel_proc_fd_pseudo pseudo;
        result = kernel_proc_fd_link_snapshot(proc_inode_pid(node->inode),
            proc_resource_identity(node->inode), proc_inode_fd(node->inode), owner, &pseudo);
        if (result) return result;
        if (!*owner) {
            /* Pathless pseudo-objects live outside this proc mount. The old
             * unscoped caller may reopen a pipe or mqueue through its OFD. */
            pathless=pseudo.kind==KERNEL_OPEN_FILE_KIND_PIPE ||
                pseudo.kind==KERNEL_OPEN_FILE_KIND_MQUEUE ? -KERNEL_ENOENT : -KERNEL_ENXIO;
        }
    } else if (path_kind) {
        result=kernel_proc_process_path_acquire(proc_inode_pid(node->inode),
            proc_resource_identity(node->inode),path_kind,0,owner);
        if (result) return result;
    } else return -KERNEL_ENOTSUP;
    if (resolve & KERNEL_VFS_RESOLVE_NO_MAGICLINKS) result=-KERNEL_ELOOP;
    else if ((resolve & KERNEL_VFS_RESOLVE_SCOPED) ||
             (pathless && (resolve & KERNEL_VFS_RESOLVE_NO_XDEV))) result=-KERNEL_EXDEV;
    else return pathless;
    if (*owner && kernel_vfs_path_release(owner)) __builtin_trap();
    return result;
}

static int proc_reopen_link(struct kernel_vfs_node *node,
                            struct kernel_heap *heap, uint32_t flags,
                            struct kernel_open_file_description **owner)
{
    uint32_t type=proc_namespace_type(proc_inode_kind(node->inode));
    if (type) {
        struct kernel_namespace *ns=0;
        int error=kernel_proc_namespace_handle(proc_inode_pid(node->inode),
            proc_resource_identity(node->inode),type,&ns);
        if(error)return error;
        error=kernel_namespace_open(ns,heap,flags,owner);
        kernel_namespace_put(ns);
        return error;
    }
    if (proc_inode_kind(node->inode) != PROC_PID_FD_LINK_KIND)
        return -KERNEL_ENOTSUP;
    return kernel_proc_fd_reopen_link(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode), proc_inode_fd(node->inode), heap,
        flags, owner);
}

int kernel_procfs_namespace_at(const struct kernel_vfs_path *path,struct kernel_namespace **owner)
{
    if(!path || !kernel_procfs_is_mount(path->file.mount))return -KERNEL_ENOENT;
    const struct kernel_vfs_node *node=path->file.private_data;
    uint32_t type=node?proc_namespace_type(proc_inode_kind(node->inode)):0;
    if(!type)return -KERNEL_ENOENT;
    return kernel_proc_namespace_handle(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode),type,owner);
}

static int proc_stat_link(struct kernel_vfs_node *node,
                          struct kernel_vfs_stat *stat)
{
    uint32_t type=proc_namespace_type(proc_inode_kind(node->inode));
    if (type) {
        struct kernel_namespace *ns=0;
        int error=kernel_proc_namespace_handle(proc_inode_pid(node->inode),
            proc_resource_identity(node->inode),type,&ns);
        if (error) return error;
        *stat=(struct kernel_vfs_stat){.mode=KERNEL_VFS_S_IFREG|0444U,.nlink=1,
            .ino=ns->id,.blksize=BOAROS_PAGE_SIZE};
        kernel_namespace_put(ns);
        return 0;
    }
    if (proc_inode_kind(node->inode) != PROC_PID_FD_LINK_KIND)
        return -KERNEL_ENOTSUP;
    return kernel_proc_fd_pseudo_stat(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode), proc_inode_fd(node->inode), stat);
}

static size_t decimal(char *buffer, uint64_t value)
{
    char reverse[24];
    size_t length = 0U;
    do {
        reverse[length++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value);
    for (size_t i = 0U; i < length; i++) buffer[i] = reverse[length - i - 1U];
    return length;
}

static int proc_space(unsigned char c)
{
    return c == ' ' || (c >= '\t' && c <= '\r');
}

static unsigned proc_digit(unsigned char c)
{
    return c >= '0' && c <= '9' ? (unsigned)(c - '0') :
           c >= 'a' && c <= 'f' ? c - 'a' + 10U :
           c >= 'A' && c <= 'F' ? c - 'A' + 10U : 16U;
}

/* Linux kstrtoull_from_user accepts an optional plus and terminal newline. */
static int proc_parse_unsigned(const char *buffer, size_t size, unsigned base,
                               uint64_t *value)
{
    char text[PROC_TIMERSLACK_WRITE_MAX + 1U];
    if (size > sizeof(text) - 1U) size = sizeof(text) - 1U;
    memcpy(text, buffer, size); text[size] = 0;
    const char *p = text;
    if (*p == '+') p++;
    if (!base) {
        base = 10;
        if (*p == '0') {
            base = 8;
            if ((p[1] == 'x' || p[1] == 'X') && proc_digit(p[2]) < 16) {
                base = 16;
                p += 2;
            }
        }
    }
    uint64_t result = 0; unsigned digits = 0; int overflow = 0;
    while (proc_digit(*p) < base) {
        unsigned digit = proc_digit(*p++); digits++;
        if (result > (UINT64_MAX - digit) / base) overflow = 1;
        result = result * base + digit;
    }
    if (overflow) return -KERNEL_ERANGE;
    if (!digits) return -KERNEL_EINVAL;
    if (*p == '\n') p++;
    if (*p) return -KERNEL_EINVAL;
    *value = result;
    return 0;
}

static int proc_number(const char *buffer, size_t limit, size_t *cursor, int *sign, uint64_t *out)
{
    size_t position = *cursor;
    while (position < limit && proc_space((unsigned char)buffer[position])) position++;
    size_t start = position;
    int negative = position < limit && buffer[position] == '-';
    if (negative) position++;
    if (position == limit || buffer[position] < '0' || buffer[position] > '9')
        return -KERNEL_EINVAL;
    unsigned base = 10;
    if (buffer[position] == '0') {
        base = 8;
        if (position + 2U < limit &&
            (buffer[position + 1U] == 'x' || buffer[position + 1U] == 'X') &&
            proc_digit((unsigned char)buffer[position + 2U]) < 16U) {
            base = 16;
            position += 2U;
        }
    }
    uint64_t value = 0;
    while (position < limit && proc_digit((unsigned char)buffer[position]) < base) {
        unsigned digit = proc_digit((unsigned char)buffer[position]);
        if (value > (UINT64_MAX - digit) / base) return -KERNEL_EINVAL;
        value = value * base + digit;
        if (++position - start >= 21U) return -KERNEL_EINVAL;
    }
    if (position < limit && buffer[position] != ' ' &&
        buffer[position] != '\t' && buffer[position] != '\n') return -KERNEL_EINVAL;
    *cursor=position;
    *sign=negative;
    *out=value;
    return 0;
}

static int proc_control(struct kernel_vfs_node *node, void *open_context, int write,
    uint64_t *offset, char *buffer, size_t size, size_t *count)
{
    unsigned kind=proc_inode_kind(node->inode);
    if (proc_fan_limit(node->inode)) {
        bool local=proc_fan_local(node->inode);
        struct kernel_namespace *ns=local ? ((struct kernel_userns_file *)open_context)->ns : NULL;
        unsigned which=node->inode-(local ? PROC_USER_FAN_FIRST : PROC_FAN_FIRST);
        *count=0;
        if (!size || *offset) return 0;
        if (write) {
            if (local && !kernel_userns_capable(kernel_credentials_current(),ns,KERNEL_CAP_SYS_RESOURCE))
                return -KERNEL_EACCES;
            uint64_t value;
            int error=proc_parse_unsigned(buffer,size,0,&value);
            if (error || value>INT32_MAX) return -KERNEL_EINVAL;
            kernel_fanotify_limit_set(ns,which,(unsigned)value);
            *count=size;
        } else {
            char text[16];
            size_t len=decimal(text,kernel_fanotify_limit_get(ns,which));
            text[len++]='\n';
            *count=size<len ? size : len;
            memcpy(buffer,text,*count);
        }
        *offset+=*count;
        return 0;
    }
    if(proc_user_map_kind(kind)) {
        const struct kernel_userns_file *map=open_context;
        return kernel_userns_control(map->ns,kind-PROC_PID_UID_MAP_KIND,write,map->opener,
            offset,buffer,size,count);
    }
    if (proc_inode_kind(node->inode) == PROC_PID_TIMERSLACK_KIND) {
        uint64_t value = 0;
        *count = 0;
        int error = write ? proc_parse_unsigned(buffer, size, 10, &value) : 0;
        if (!error) error = kernel_proc_timerslack(proc_inode_pid(node->inode),
            proc_inode_identity(node->inode), &value, write);
        if (error) return error;
        if (write) {
            *count = size;
            return 0;
        }
        char text[21];
        size_t length = decimal(text, value);
        text[length++] = '\n';
        if (*offset >= length) return 0;
        length -= (size_t)*offset;
        if (length > size) length = size;
        memcpy(buffer, text + *offset, length);
        *offset += length;
        *count = length;
        return 0;
    }
    if (proc_inode_kind(node->inode) == PROC_PID_OOM_ADJ_KIND) {
        int value=0;
        *count=0;
        if(write) {
            size_t start=0,end=size;
            while(start<end && proc_space(buffer[start]))start++;
            while(end>start && proc_space(buffer[end-1]))end--;
            int negative=start<end && buffer[start]=='-';
            if(negative)start++;
            uint64_t magnitude;
            if(start==end || (negative && buffer[start]=='+') ||
               proc_parse_unsigned(buffer+start,end-start,0,&magnitude) || magnitude>1000)
                return -KERNEL_EINVAL;
            value=negative?-(int)magnitude:(int)magnitude;
        }
        int error=kernel_proc_oom_adjust(proc_inode_pid(node->inode),proc_inode_identity(node->inode),
            proc_inode_is_thread(node->inode),&value,write);
        if(error)return error;
        if(write) { *count=size;return 0; }
        char text[24];size_t len=0;
        if(value<0) { text[len++]='-';value=-value; }
        len+=decimal(text+len,(unsigned)value);
        text[len++]='\n';
        if(*offset>=len)return 0;
        *count=len-*offset<size?len-*offset:size;
        memcpy(buffer,text+*offset,*count);
        *offset+=*count;
        return 0;
    }
    if (proc_inode_kind(node->inode) == PROC_PID_FILTER_KIND) {
        uint64_t parsed = 0;
        *count = 0;
        int error = write ? proc_parse_unsigned(buffer, size > 34 ? 34 : size, 0, &parsed) : 0;
        if (error) return error;
        if (parsed > UINT32_MAX) return -KERNEL_ERANGE;
        unsigned value = (unsigned)parsed;
        int result = kernel_proc_coredump_filter(proc_inode_pid(node->inode),
            proc_inode_identity(node->inode), proc_inode_is_thread(node->inode), &value, write);
        if (result < 0) return result;
        if (write) { *count = size; return 0; }
        if (!result || *offset >= 9) return 0;
        char text[9];
        for (unsigned i = 0; i < 8; i++) text[i] = "0123456789abcdef"[(value >> ((7-i)*4)) & 15];
        text[8] = '\n';
        size_t length = 9 - (size_t)*offset;
        if (length > size) length = size;
        memcpy(buffer, text + *offset, length); *offset += length; *count = length;
        return 0;
    }
    if (proc_inode_kind(node->inode) == PROC_PID_COMM_KIND || proc_inode_kind(node->inode) == PROC_TID_COMM_KIND) {
        if (!write || size > 15U) return -KERNEL_EINVAL;
        char name[16] = {0};
        if (size) memcpy(name, buffer, size);
        int error = kernel_proc_comm(proc_inode_pid(node->inode), proc_inode_identity(node->inode),
            proc_inode_is_thread(node->inode), name, 1);
        if (!error) *count = size;
        return error;
    }

    *count = 0;
#if BOAROS_COST_DIAGNOSTICS
    if (node->inode == PROC_COST_CONTROL_INODE) {
        if (!write) return -KERNEL_EACCES;
        int result = kernel_cost_control(buffer, size);
        if (!result) { *count = size; *offset += size; }
        return result;
    }
#endif
    if (!size) return 0;
    if (write && proc_vm_readonly(node->inode)) return -KERNEL_EACCES;
    if (node->inode == PROC_HOSTNAME_INODE || node->inode == PROC_DOMAINNAME_INODE) {
        enum kernel_uts_name which = node->inode == PROC_HOSTNAME_INODE ?
            KERNEL_UTS_HOSTNAME : KERNEL_UTS_DOMAINNAME;
        if (write) {
            size_t length = 0;
            while (length < size && length < KERNEL_UTS_NAME_MAX &&
                   buffer[length] && buffer[length] != '\n') length++;
            if (kernel_uts_name_write(kernel_task_uts_namespace(),which, *offset, buffer, length)) *offset += size;
            *count = size;
        } else {
            struct kernel_utsname name;
            kernel_uts_snapshot(kernel_task_uts_namespace(),&name);
            const char *field = which == KERNEL_UTS_HOSTNAME ? name.nodename : name.domainname;
            size_t length = strlen(field);
            if (*offset > length) return 0;
            length -= (size_t)*offset;
            if (length > size) length = size;
            if (length) memcpy(buffer, field + *offset, length);
            if (length < size) buffer[length++] = '\n';
            *count = length;
            *offset += length;
        }
        return 0;
    }
    if (node->inode==PROC_TAINTED_INODE) {
        if (write) {
            if (!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN))
                return -KERNEL_EPERM;
            uint64_t flags;
            if (*offset || size>21) return -KERNEL_EINVAL;
            int error=proc_parse_unsigned(buffer,size,0,&flags);
            if (error) return error;
            /* A write can mark the running kernel, but cannot clear flags. */
            __atomic_fetch_or(&kernel_taint_flags,(uint32_t)flags & PROC_TAINT_MASK,__ATOMIC_RELAXED);
            *count=size;
        } else if (!*offset) {
            char text[21];
            size_t length=decimal(text,__atomic_load_n(&kernel_taint_flags,__ATOMIC_RELAXED));
            text[length++]='\n';
            *count=length<size?length:size;
            memcpy(buffer,text,*count);
        }
        *offset+=*count;
        return 0;
    }
    if (proc_net_control_value(node->inode)) {
        int tag_control=proc_ipv4_tag_value(node->inode);
        unsigned value=0;
        int32_t tag=0;
        if (write) {
            uint64_t input;
            if (*offset) return -KERNEL_EINVAL;
            const char *number=buffer;
            size_t length=size;
            int negative=0;
            if (tag_control) {
                while (length && proc_space(*number)) { number++; length--; }
                while (length && proc_space(number[length-1])) length--;
                if (length && *number=='-') { negative=1; number++; length--; }
                if (!length || proc_digit(*number)>=10) return -KERNEL_EINVAL;
            }
            if (length>21 || proc_parse_unsigned(number,length,0,&input) ||
                input>(uint64_t)INT32_MAX+negative) return -KERNEL_EINVAL;
            if (tag_control) tag=(int32_t)(negative ? -(int64_t)input : (int64_t)input);
            else value=(unsigned)input;
        }
        int result=0;
        if (tag_control) {
            unsigned key=node->inode==PROC_IPV4_TAG_DEFAULT_INODE ? KERNEL_IPV4_CONF_DEFAULT :
                         (unsigned)(node->inode-PROC_IPV4_TAG_INODE);
            result=kernel_netns_ipv4_tag_control(key,write,&tag);
        } else if (proc_socket_buffer_value(node->inode)) {
            int sending=node->inode==PROC_WMEM_MAX_INODE || node->inode==PROC_WMEM_MAX_RO_INODE;
            if (!write) value=kernel_socket_buffer_max(sending);
            else if (node->inode>=PROC_RMEM_MAX_RO_INODE) return -KERNEL_EACCES;
            else result=kernel_set_socket_buffer_max(sending,value);
        } else if (proc_redirect_value(node->inode)) {
            uint64_t encoded=node->inode-PROC_REDIRECT_INODE(0);
            unsigned control, key;
            if (node->inode<PROC_REDIRECT_INODE(0)) {
                control=(unsigned)(node->inode-PROC_REDIRECT_DEFAULT_INODE);
                key=KERNEL_IPV4_CONF_DEFAULT;
            } else {
                control=(unsigned)(encoded/PROC_IGMP_INTERFACE_INODE);
                key=(unsigned)(encoded%PROC_IGMP_INTERFACE_INODE);
            }
            result=kernel_netns_ipv4_redirect_control(control,key,write,&value);
        } else {
            enum kernel_igmp_control control=node->inode==PROC_IGMP_MEMBERSHIPS_INODE ? KERNEL_IGMP_MEMBERSHIPS :
                node->inode==PROC_IGMP_SOURCE_LIMIT_INODE ? KERNEL_IGMP_SOURCE_LIMIT : KERNEL_IGMP_VERSION;
            unsigned key=node->inode>PROC_IGMP_VERSION_INODE ? (unsigned)(node->inode-PROC_IGMP_VERSION_INODE) : 0;
            result=kernel_netns_igmp_control(control,key,write,&value);
        }
        if (result) return result;
        if (write) *count=size;
        else {
            char text[16];
            size_t length=0;
            if (tag<0) text[length++]='-';
            if (tag_control) value=(unsigned)(tag<0 ? -(int64_t)tag : tag);
            length+=decimal(text+length,value);
            text[length++]='\n';
            if (*offset>=length) return 0;
            length-=(size_t)*offset;
            *count=length<size?length:size;
            memcpy(buffer,text+*offset,*count);
        }
        *offset+=*count;
        return 0;
    }
    int ipc_limit = proc_is_ipc_limit(node->inode);
    if (!write) {
        if (*offset) return 0;
        if (ipc_limit || proc_is_pipe_limit(node->inode)) {
            char text[48];
            size_t length=0;
            if (ipc_limit) {
                enum kernel_ipc_limit field=proc_ipc_field(node->inode);
                unsigned fields=node->inode==PROC_SEM_LIMIT_INODE ? 4U : 1U;
                for (unsigned i=0; i<fields; ++i) {
                    uint64_t value;
                    int error=kernel_ipc_limit_read(open_context,field+i,&value);
                    if (error) return error;
                    if (i) text[length++]='\t';
                    if (field>=KERNEL_SEM_LIMIT_MSL && (int32_t)value<0) {
                        text[length++]='-';
                        value=-(int64_t)(int32_t)value;
                    }
                    length+=decimal(text+length,value);
                }
            } else length=decimal(text,kernel_pipe_user_limit(node->inode==PROC_PIPE_HARD_INODE));
            text[length++]='\n';
            if (size < length) length = size;
            memcpy(buffer, text, length);
            *count = length;
            *offset += length;
            return 0;
        }
        int64_t value;
        if (node->inode==PROC_AIO_NR_INODE || node->inode==PROC_AIO_MAX_NR_INODE || proc_huge_limit(node->inode)) {
            uint64_t limit;
            if (proc_huge_limit(node->inode)) {
                struct kernel_hstate_snapshot snapshot;
                int error=kernel_hstate_default_snapshot(node->instance->heap->page_allocator,&snapshot);
                if (error) return error;
                limit=node->inode==PROC_NR_HUGEPAGES_INODE ? snapshot.persistent : snapshot.overcommit;
            } else limit=kernel_aio_quota(node->inode==PROC_AIO_MAX_NR_INODE);
            char text[24];
            size_t length=decimal(text,limit);
            text[length++]='\n';
            if (size<length) length=size;
            memcpy(buffer,text,length);
            *count=length;
            *offset+=length;
            return 0;
        }
        if (node->inode == PROC_LEASE_BREAK_TIME_INODE)
            value = kernel_vfs_lease_break_time();
        else if (node->inode == PROC_PIPE_MAX_SIZE_INODE)
            value = kernel_pipe_max_size();
        /* Ordinary private mappings have no global commit reservation.
         * Physical pages are charged as they are materialized. */
        else if (node->inode == PROC_OVERCOMMIT_MEMORY_INODE)
            value = 1;
        else if (node->inode == PROC_MIN_FREE_INODE)
            value = physical_page_min_free(node->instance->heap->page_allocator)*(BOAROS_PAGE_SIZE/1024);
        else if (node->inode == PROC_CACHE_PRESSURE_INODE)
            value = kernel_vfs_cache_pressure();
        else if (proc_is_key_quota(node->inode))
            value = kernel_keys_quota_get(node->inode - PROC_KEY_QUOTA_FIRST_INODE);
        else if (proc_is_inotify_limit(node->inode))
            value = kernel_inotify_limit_get(node->inode - PROC_INOTIFY_LIMIT_FIRST_INODE);
        else if (node->inode == PROC_RR_TIMESLICE_INODE)
            value = (int64_t)(kernel_sched_rr_slice_ns() / UINT64_C(1000000));
        else if (node->inode == PROC_UNPRIVILEGED_BPF_INODE)
            value = kernel_bpf_unprivileged_get();
#if defined(BOAROS_ARCH_AARCH64)
        else if (node->inode == PROC_SVE_DEFAULT_INODE)
            value = aarch64_sve_default_vl();
        else if (node->inode == PROC_SME_DEFAULT_INODE)
            value = aarch64_sme_default_vl();
        else if (node->inode == PROC_TAGGED_ADDR_DISABLED_INODE)
            value = aarch64_tagged_addr_disabled();
#endif
        else {
            int64_t period, runtime;
            kernel_scheduler_rt_bandwidth_get(&period, &runtime);
            value = node->inode == PROC_RT_RUNTIME_INODE ? runtime : period;
        }
        char text[24];
        size_t length = 0;
        if (value < 0) text[length++] = '-';
        length += decimal(text + length, value < 0 ? (uint64_t)-value : (uint64_t)value);
        text[length++] = '\n';
        if (length > size) length = size;
        memcpy(buffer, text, length);
        *count = length;
        *offset += length;
        return 0;
    }
    /* Linux first-position-only sysctl still copies the whole write first. */
    if (*offset) { *count = size; *offset += size; return 0; }
    size_t limit = size > BOAROS_PAGE_SIZE - 1U ? BOAROS_PAGE_SIZE - 1U : size;
    size_t position = 0;
    int negative;
    uint64_t value;
    if (proc_number(buffer,limit,&position,&negative,&value)) return -KERNEL_EINVAL;
    if (ipc_limit) {
        enum kernel_ipc_limit field=proc_ipc_field(node->inode);
        unsigned fields=node->inode==PROC_SEM_LIMIT_INODE ? 4U : 1U;
        /* proc_dointvec commits a valid prefix. Only SEMMNI is rolled
         * back on a range error, so validate it before storing that item. */
        for (unsigned i=0; i<fields; ++i) {
            if (i && proc_number(buffer,limit,&position,&negative,&value)) return -KERNEL_EINVAL;
            if (field >= KERNEL_MSG_LIMIT_MAX) {
                if (value>(negative ? UINT64_C(2147483648) : INT32_MAX)) return -KERNEL_EINVAL;
                if (negative) value=(uint32_t)(-(int64_t)value);
            } else if (negative) return -KERNEL_EINVAL;
            int error=kernel_ipc_limit_set(open_context,field+i,value);
            if (error) return error;
            while (position < limit && proc_space((unsigned char)buffer[position])) position++;
            if (position==limit) break;
        }
        *count=size-(limit-position);
        *offset+=*count;
        return 0;
    }
    if (!proc_huge_limit(node->inode) && node->inode!=PROC_AIO_MAX_NR_INODE &&
        node->inode!=PROC_PIPE_MAX_SIZE_INODE && !proc_is_pipe_limit(node->inode) &&
        value > (negative ? UINT64_C(2147483648) : INT32_MAX)) return -KERNEL_EINVAL;
    int result;
    if (node->inode==PROC_DROP_CACHES_INODE) {
        if (negative || !value || value>4) return -KERNEL_EINVAL;
        kernel_vfs_drop_caches(node->instance->heap->page_allocator,(unsigned)value);
        result=0;
    } else if (node->inode==PROC_COMPACT_MEMORY_INODE) {
        if (negative || value!=1) return -KERNEL_EINVAL;
        kernel_memory_compact(node->instance->heap->page_allocator);
        result=0;
    } else if (node->inode==PROC_CACHE_PRESSURE_INODE) {
        if (negative && value) return -KERNEL_EINVAL;
        kernel_vfs_set_cache_pressure((unsigned)value);
        result=0;
    } else if (node->inode==PROC_LEASE_BREAK_TIME_INODE) {
        kernel_vfs_set_lease_break_time((int)(negative ? -(int64_t)value : (int64_t)value));
        result=0;
    } else if (node->inode==PROC_PIPE_MAX_SIZE_INODE) {
        result=negative ? -KERNEL_EINVAL : kernel_pipe_set_max_size(value);
    } else if (proc_is_pipe_limit(node->inode)) {
        if (negative) return -KERNEL_EINVAL;
        kernel_pipe_set_user_limit(node->inode==PROC_PIPE_HARD_INODE,value);
        result=0;
    } else if (proc_is_key_quota(node->inode)) {
        result = negative ? -KERNEL_EINVAL :
            kernel_keys_quota_set(node->inode - PROC_KEY_QUOTA_FIRST_INODE, (unsigned)value);
    } else if (proc_is_inotify_limit(node->inode)) {
        if (negative && value) return -KERNEL_EINVAL;
        kernel_inotify_limit_set(node->inode - PROC_INOTIFY_LIMIT_FIRST_INODE, (unsigned)value);
        result=0;
    } else if (node->inode==PROC_AIO_MAX_NR_INODE) {
        if (negative) return -KERNEL_EINVAL;
        kernel_aio_set_max(value);
        result=0;
    } else if (proc_huge_limit(node->inode)) {
        if (negative) return -KERNEL_EINVAL;
        result=node->inode==PROC_NR_HUGEPAGES_INODE ? kernel_hstate_set_default_pool(node->instance->heap,value) :
            kernel_hstate_set_overcommit(node->instance->heap,value);
#if defined(BOAROS_ARCH_AARCH64)
    } else if (node->inode == PROC_SVE_DEFAULT_INODE) {
        result = aarch64_sve_set_default_vl((int)(negative ? -(int64_t)value : (int64_t)value));
    } else if (node->inode == PROC_SME_DEFAULT_INODE) {
        result = aarch64_sme_set_default_vl((int)(negative ? -(int64_t)value : (int64_t)value));
    } else if (node->inode == PROC_TAGGED_ADDR_DISABLED_INODE) {
        if (negative || value > 1) return -KERNEL_EINVAL;
        aarch64_set_tagged_addr_disabled((unsigned)value);
        result = 0;
#endif
    } else if(node->inode==PROC_UNPRIVILEGED_BPF_INODE)
        result=negative || value>2?-KERNEL_EINVAL:kernel_bpf_unprivileged_set((unsigned)value);
    else if (node->inode == PROC_RR_TIMESLICE_INODE)
        result = kernel_sched_rr_slice_set_ms(negative ? -(int64_t)value : (int64_t)value);
    else result = kernel_scheduler_rt_bandwidth_set(
        node->inode == PROC_RT_RUNTIME_INODE, negative ? -(int64_t)value : (int64_t)value);
    if (result) return result;
    while (position < limit && proc_space((unsigned char)buffer[position])) position++;
    *count = size - (limit - position);
    *offset += *count;
    return 0;
}

static size_t append_kib(char *buffer, const char *label, uint64_t bytes)
{
    size_t length = strlen(label);
    memcpy(buffer, label, length);
    length += decimal(buffer + length, bytes / 1024U);
    memcpy(buffer + length, " kB\n", 4U);
    return length + 4U;
}

static size_t append_hundredths(char *buffer, uint64_t value)
{
    size_t length = decimal(buffer, value / 100U);
    buffer[length++] = '.';
    buffer[length++] = (char)('0' + value / 10U % 10U);
    buffer[length++] = (char)('0' + value % 10U);
    return length;
}

struct proc_mount_entry {
    char *names; /* Mountpoint followed by filesystem root, captured together. */
    struct kernel_vfs_path *path;
    struct kernel_vfs_path *mount_root;
    const char *source;
    const char *bpf_type;
    uint64_t id,parent,device,shared,master,dominating;
    uint64_t proc_policy;
    struct kernel_vfat_options fat_options;
    uint8_t unbindable,super_read_only,super_sync_flags;
    uint8_t is_proc, is_tmpfs, is_devpts, is_fat, nsdelegate;
    uint8_t read_only,nosuid,nodev,noexec,nosymfollow,atime_policy;
};

#pragma weak kernel_vfat_mount_options
#pragma weak kernel_cgroup_nsdelegate
static size_t append_mount_policy(char *buffer, const struct proc_mount_entry *entry)
{
    size_t used=0;
    if(entry->nsdelegate){memcpy(buffer,",nsdelegate",11);used=11;}
    if (entry->is_fat) {
        const struct kernel_vfat_options *fat=&entry->fat_options;
        memcpy(buffer+used,",uid=",5);used+=5;
        used+=decimal(buffer+used,fat->uid);
        memcpy(buffer+used,",gid=",5);used+=5;
        used+=decimal(buffer+used,fat->gid);
        const uint32_t masks[]={fat->fmask,fat->dmask};
        const char *names[]={",fmask=",",dmask="};
        for (unsigned i=0;i<2;i++) {
            memcpy(buffer+used,names[i],7);used+=7;
            for (int shift=9;shift>=0;shift-=3) buffer[used++]='0'+((masks[i]>>shift)&7U);
        }
    } else if (entry->is_proc) {
        uint32_t gid=(uint32_t)entry->proc_policy;
        unsigned hide=(uint8_t)(entry->proc_policy>>PROC_HIDE_SHIFT);
        if (gid!=UINT32_MAX) {
            memcpy(buffer+used,",gid=",5);used+=5;
            used+=decimal(buffer+used,gid);
        }
        if (hide) {
            memcpy(buffer+used,",hidepid=",9);used+=9;
            used+=decimal(buffer+used,hide);
        }
        if (entry->proc_policy&KERNEL_PROC_MOUNT_PIDONLY) {
            memcpy(buffer+used,",subset=pid",11);used+=11;
        }
    }
    return used;
}

static void release_mount_entries(struct kernel_heap *heap,
                                   struct proc_mount_entry **owner,
                                   size_t count)
{
    if (!*owner) return;
    for (size_t i = 0U; i < count; i++) {
        if((*owner)[i].names)kernel_heap_release(heap,(*owner)[i].names);
        if ((*owner)[i].path && kernel_vfs_path_release(&(*owner)[i].path))
            __builtin_trap();
        if ((*owner)[i].mount_root &&
            kernel_vfs_path_release(&(*owner)[i].mount_root))
            __builtin_trap();
    }
    kernel_heap_release(heap, *owner);
    *owner = 0;
}

static size_t append_escaped(char *buffer, const char *source)
{
    size_t used = 0U;
    for (; *source; source++) {
        unsigned char c = (unsigned char)*source;
        if (c == ' ' || c == '\t' || c == '\n' || c == '\\' || c == '#') {
            buffer[used++] = '\\';
            buffer[used++] = (char)('0' + ((c >> 6U) & 7U));
            buffer[used++] = (char)('0' + ((c >> 3U) & 7U));
            buffer[used++] = (char)('0' + (c & 7U));
        } else buffer[used++] = (char)c;
    }
    return used;
}

static int proc_mounts_snapshot(struct kernel_vfs_node *node,
                                struct kernel_heap *heap,
                                char **buffer, size_t *length)
{
    KERNEL_LOCK_SCOPE(topology);kernel_vfs_mount_topology_lock(&topology);
    struct kernel_fs_mounts mounts __attribute__((cleanup(kernel_fs_mounts_release)))={0};
    int result=kernel_proc_mounts_snapshot(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode),&mounts);
    if (result) return result;
    struct kernel_vfs_path *root_path=mounts.root;
    struct kernel_vfs_mount *top=kernel_vfs_path_mount(mounts.top);
    char *data=NULL,*path_text=NULL;
    struct proc_mount_entry *entries = 0;
    size_t captured = 0U;
    int information=proc_inode_kind(node->inode)==PROC_PID_MOUNTINFO_KIND;
    {
        size_t count=0;
        for(struct kernel_vfs_mount *it=top;it;it=kernel_vfs_mount_next(it,top))count++;
        if(!count || count>SIZE_MAX/sizeof(*entries) || count>SIZE_MAX/(12U*KERNEL_FS_PATH_MAX+256U))return -KERNEL_EOVERFLOW;
        enum kernel_heap_status hs=kernel_heap_allocate_zeroed(heap,count,sizeof(*entries),(void **)&entries);
        if(hs)return hs==KERNEL_HEAP_STATUS_EMPTY?-KERNEL_ENOMEM:-KERNEL_EIO;
        hs=kernel_heap_allocate(heap,2U*KERNEL_FS_PATH_MAX,(void **)&path_text);
        if(hs){result=hs==KERNEL_HEAP_STATUS_EMPTY?-KERNEL_ENOMEM:-KERNEL_EIO;goto Finish;}
        for(struct kernel_vfs_mount *it=top;it;it=kernel_vfs_mount_next(it,top)) {
            struct kernel_vfs_path *path=it==top?mounts.top:it->root_path;
            struct kernel_vfs_path *mount_root=it==top?mounts.top:it->root_path;
            if(!path || !mount_root || kernel_vfs_path_acquire(path) || kernel_vfs_path_acquire(mount_root))__builtin_trap();
            struct proc_mount_entry *e=&entries[captured++];
            e->path=path;e->mount_root=mount_root;e->source=it->source_name;
            struct kernel_vfs_instance *instance=it->private_data;
            e->bpf_type=kernel_vfs_mount_type(it);
            e->nsdelegate=e->bpf_type && !strcmp(e->bpf_type,"cgroup2") && kernel_cgroup_nsdelegate();
            e->is_proc=kernel_procfs_is_mount(it);e->is_tmpfs=kernel_tmpfs_is_mount(it);e->is_devpts=kernel_devpts_is_mount(it);
            if (e->is_proc) e->proc_policy=kernel_procfs_mount_policy(it);
            e->is_fat=kernel_vfat_mount_options && kernel_vfat_mount_options(it,&e->fat_options);
            e->nosuid=it->nosuid;e->nodev=it->nodev;e->noexec=it->noexec;e->atime_policy=it->atime_policy;
            e->nosymfollow=it->nosymfollow;
            e->read_only=kernel_vfs_mount_is_readonly(it);e->super_read_only=instance->read_only;
            e->super_sync_flags=kernel_vfs_super_sync_flags(instance);
            e->id=it->id;e->parent=it->parent?it->parent->id:it->id;e->device=instance->device_id;
            e->shared=it->propagation_group;e->master=it->master?it->master->propagation_group:0;
            e->unbindable=it->unbindable;
            e->dominating=kernel_vfs_mount_dominating_group(it,root_path);
            result=kernel_vfs_path_string(path,root_path,path_text,KERNEL_FS_PATH_MAX);
            if(result==-KERNEL_ENOENT){result=0;continue;}
            if(result)goto Finish;
            path_text[KERNEL_FS_PATH_MAX]=0;
            if(information) {
                result=kernel_vfs_path_filesystem_string(mount_root,path_text+KERNEL_FS_PATH_MAX,KERNEL_FS_PATH_MAX);
                if(result)goto Finish;
            }
            size_t first=strlen(path_text)+1,second=strlen(path_text+KERNEL_FS_PATH_MAX)+1;
            hs=kernel_heap_allocate(heap,first+second,(void **)&e->names);
            if(hs){result=hs==KERNEL_HEAP_STATUS_EMPTY?-KERNEL_ENOMEM:-KERNEL_EIO;goto Finish;}
            memcpy(e->names,path_text,first);memcpy(e->names+first,path_text+KERNEL_FS_PATH_MAX,second);
        }
    }
    kernel_lock_scope_release(&topology);
    kernel_heap_release(heap,path_text);path_text=NULL;
    size_t capacity = captured * (12U * KERNEL_FS_PATH_MAX + 256U);
    enum kernel_heap_status allocation = kernel_heap_allocate(heap, capacity,
                                                              (void **)&data);
    if (allocation != KERNEL_HEAP_STATUS_OK) {
        result = allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM
                                                        : -KERNEL_EIO;
        goto Finish;
    }
    size_t used = 0U;
    for (size_t i = 0U; i < captured; i++) {
        if(!entries[i].names)continue;
        const char *mountpoint=entries[i].names;
        const char *filesystem_root=mountpoint+strlen(mountpoint)+1;
        const char *source = entries[i].source ? entries[i].source :
                             entries[i].bpf_type ? entries[i].bpf_type :
                             entries[i].is_proc ? "proc" :
                             entries[i].is_tmpfs ? "tmpfs" : entries[i].is_devpts ? "devpts" : "rootfs";
        const char *kind = entries[i].bpf_type ? entries[i].bpf_type :
                           entries[i].is_proc ? "proc" :
                           entries[i].is_tmpfs ? "tmpfs" : entries[i].is_devpts ? "devpts" : "ext4";
        if(information) {
            /* Capacity reserves escaped source, mountpoint, filesystem root
             * and bounded numeric fields for each captured entry. */
            used+=decimal(data+used,entries[i].id);data[used++]=' ';
            used+=decimal(data+used,entries[i].parent);data[used++]=' ';
            used+=decimal(data+used,((entries[i].device>>8U)&0xfffU)|((entries[i].device>>32U)&UINT64_C(0xfffff000)));data[used++]=':';
            used+=decimal(data+used,(entries[i].device&255U)|((entries[i].device>>12U)&UINT64_C(0xffffff00)));data[used++]=' ';
            used+=append_escaped(data+used,filesystem_root);data[used++]=' ';
            used+=append_escaped(data+used,mountpoint);
        }
        const char *sync=entries[i].super_sync_flags&VFS_MS_SYNCHRONOUS ? ",sync" : "";
        const char *dirsync=entries[i].super_sync_flags&VFS_MS_DIRSYNC ? ",dirsync" : "";
        const char *options[]={entries[i].read_only?" ro":" rw",
            information?"":sync,information?"":dirsync,
            entries[i].nosuid?",nosuid":"",entries[i].nodev?",nodev":"",
            entries[i].noexec?",noexec":"",entries[i].nosymfollow?",nosymfollow":"",
            entries[i].atime_policy&VFS_ATIME_NONE?",noatime":
                entries[i].atime_policy&VFS_ATIME_STRICT?"":",relatime",
            entries[i].atime_policy&VFS_ATIME_NODIR?",nodiratime":""," 0 0\n"};
        if(information) {
            for(size_t j=0;j+1<sizeof(options)/sizeof(options[0]);j++) {
                size_t n=strlen(options[j]);memcpy(data+used,options[j],n);used+=n;
            }
            const char *labels[]={" shared:"," master:"," propagate_from:"};
            uint64_t values[]={entries[i].shared,entries[i].master,
                entries[i].dominating!=entries[i].master?entries[i].dominating:0};
            for(unsigned j=0;j<3;j++)if(values[j]) {
                size_t n=strlen(labels[j]);memcpy(data+used,labels[j],n);used+=n;used+=decimal(data+used,values[j]);
            }
            if(entries[i].unbindable){memcpy(data+used," unbindable",11);used+=11;}
            memcpy(data+used," - ",3);used+=3;
            size_t n=strlen(kind);memcpy(data+used,kind,n);used+=n;data[used++]=' ';
            used+=append_escaped(data+used,source);
            const char *super[]={entries[i].super_read_only?" ro":" rw",sync,dirsync};
            for (size_t j=0;j<sizeof(super)/sizeof(super[0]);j++) {
                n=strlen(super[j]);memcpy(data+used,super[j],n);used+=n;
            }
            used+=append_mount_policy(data+used,&entries[i]);
            data[used++]='\n';
            continue;
        }
        size_t suffix_length=0;
        for (size_t j=0;j<sizeof(options)/sizeof(options[0]);j++) suffix_length+=strlen(options[j]);
        size_t needed = 4U * strlen(source) + 1U + 4U * strlen(mountpoint) +
                        1U + strlen(kind) + suffix_length + 1U;
        if (needed > capacity - used) { result = -KERNEL_EOVERFLOW; goto Finish; }
        size_t part;
        used += append_escaped(data + used, source);
        data[used++] = ' ';
        used += append_escaped(data + used, mountpoint);
        data[used++] = ' ';
        part = strlen(kind);
        memcpy(data + used, kind, part);
        used += part;
        for (size_t j=0;j+1<sizeof(options)/sizeof(options[0]);j++) {
            part=strlen(options[j]);memcpy(data+used,options[j],part);used+=part;
        }
        used+=append_mount_policy(data+used,&entries[i]);
        memcpy(data+used," 0 0\n",5);used+=5;
    }
    data[used] = '\0';
    *buffer = data;
    *length = used;
    data = 0;
    result = 0;
Finish:
    kernel_lock_scope_release(&topology);
    if (path_text) kernel_heap_release(heap, path_text);
    if (data) kernel_heap_release(heap, data);
    release_mount_entries(heap, &entries, captured);
    return result;
}

static size_t append_number_line(char *buffer, const char *label,
                                 uint64_t number, const char *unit)
{
    size_t used = strlen(label);
    memcpy(buffer, label, used);
    used += decimal(buffer + used, number);
    size_t suffix = strlen(unit);
    memcpy(buffer + used, unit, suffix);
    return used + suffix;
}

static void proc_credential_release(const struct kernel_credentials **cred)
{ kernel_credentials_put(*cred); }

static int proc_process_snapshot(struct kernel_vfs_node *node,
                                 struct kernel_heap *heap,
                                 char **buffer, size_t *length)
{
    struct kernel_proc_process_snapshot process;
    int thread = proc_inode_is_thread(node->inode);
    int result = kernel_proc_snapshot_in(((struct procfs_mount *)node->instance->backend_data)->pid_view,
        proc_inode_pid(node->inode), proc_inode_identity(node->inode), thread, &process);
    /* The path was already opened. A vanished thread has no task to read. */
    if (thread && result == -KERNEL_ENOENT) return -KERNEL_ESRCH;
    if (result) return result;
    const struct kernel_credentials *cred __attribute__((cleanup(proc_credential_release)))=process.credentials;
    size_t capacity=1536U+process.namespace_count*KERNEL_PID_ROLES*12U+(cred->groups?(size_t)cred->groups->count*11U:0U);
    char *data = 0;
    enum kernel_heap_status allocation = kernel_heap_allocate(heap, capacity,
                                                              (void **)&data);
    if (allocation != KERNEL_HEAP_STATUS_OK)
        return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM
                                                      : -KERNEL_EIO;
    size_t used = 0U;
    if (proc_inode_kind(node->inode) == PROC_PID_STAT_KIND ||
        proc_inode_kind(node->inode) == PROC_TID_STAT_KIND) {
        used = decimal(data, (uint32_t)process.pid);
        data[used++] = ' ';
        data[used++] = '(';
        size_t name = strlen(process.comm);
        memcpy(data + used, process.comm, name);
        used += name;
        data[used++] = ')';
        data[used++] = ' ';
        data[used++] = process.state;
        const uint64_t prefix[] = {
            (uint32_t)process.ppid, (uint32_t)process.process_group,
            (uint32_t)process.session_id, process.tty_nr,
        };
        for (size_t i = 0U; i < sizeof(prefix) / sizeof(prefix[0]); i++) {
            data[used++] = ' ';
            used += decimal(data + used, prefix[i]);
        }
        data[used++] = ' ';
        if (process.tty_pgrp < 0) {
            data[used++] = '-';
            used += decimal(data + used, (uint32_t)(-process.tty_pgrp));
        } else used += decimal(data + used, (uint32_t)process.tty_pgrp);
        const uint64_t fields[] = {
            0U, process.minor_faults, process.child_minor_faults,
            process.major_faults, process.child_major_faults,
            process.user_ticks, process.kernel_ticks,
            process.child_user_ticks, process.child_kernel_ticks,
            (uint64_t)(int64_t)process.scheduling_priority,
            (uint64_t)(int64_t)process.scheduling_nice, process.threads, 0U, process.start_ticks,
            process.virtual_bytes, process.resident_pages,
            process.rss_limit, process.start_code, process.end_code,
            process.start_stack, 0U, 0U,
            process.signal_pending & UINT64_C(0x7fffffff), process.signal_blocked & UINT64_C(0x7fffffff),
            process.signal_ignored & UINT64_C(0x7fffffff), process.signal_caught & UINT64_C(0x7fffffff),
            process.wait_channel_flag, 0U, 0U, 17U, process.processor, process.rt_priority,
            process.scheduling_policy,
        };
        for (size_t i = 0U; i < sizeof(fields) / sizeof(fields[0]); i++) {
            data[used++] = ' ';
            if (i == 29U && thread) {
                data[used++] = '-'; data[used++] = '1';
            } else if (i == 9U && process.scheduling_priority < 0) {
                data[used++] = '-';
                used += decimal(data + used,
                                (uint32_t)-process.scheduling_priority);
            } else if(i==10U && process.scheduling_nice<0) {
                data[used++]='-';used+=decimal(data+used,(uint32_t)-process.scheduling_nice);
            } else used += decimal(data + used, fields[i]);
        }
        data[used++] = '\n';
    } else {
        static const char name_prefix[] = "Name:\t";
        memcpy(data, name_prefix, sizeof(name_prefix) - 1U);
        used = sizeof(name_prefix) - 1U;
        for (const char *it = process.comm; *it; it++) {
            if (*it == '\n' || *it == '\\') {
                data[used++] = '\\';
                data[used++] = *it == '\n' ? 'n' : '\\';
            } else data[used++] = *it;
        }
        data[used++] = '\n';
        static const char state_prefix[] = "State:\t";
        memcpy(data + used, state_prefix, sizeof(state_prefix) - 1U);
        used += sizeof(state_prefix) - 1U;
        data[used++] = process.state;
        const char *state_name = process.state == 'R' ? " (running)\n" :
                                 process.state == 'Z' ? " (zombie)\n" :
                                 process.state == 'T' ? " (stopped)\n" :
                                 process.state == 't' ? " (tracing stop)\n" :
                                                        " (sleeping)\n";
        size_t state_length = strlen(state_name);
        memcpy(data + used, state_name, state_length);
        used += state_length;
        used += append_number_line(data + used, "Tgid:\t",
                                   (uint32_t)process.tgid, "\n");
        used += append_number_line(data + used, "Pid:\t",
                                   (uint32_t)process.pid, "\n");
        used += append_number_line(data + used, "PPid:\t",
                                   (uint32_t)process.ppid, "\n");
        used += append_number_line(data + used, "TracerPid:\t",
                                   (uint32_t)process.tracer_pid, "\n");
        const char *namespace_labels[KERNEL_PID_ROLES] = {"NSpid:\t", "NStgid:\t", "NSpgid:\t", "NSsid:\t"};
        for (unsigned role = 0; role < KERNEL_PID_ROLES; role++) {
            size_t part = strlen(namespace_labels[role]);
            memcpy(data + used, namespace_labels[role], part); used += part;
            for (unsigned n = 0; n < process.namespace_count; n++) {
                if (n) data[used++] = '\t';
                used += decimal(data + used, process.namespace_ids[n][role]);
            }
            data[used++] = '\n';
        }
        used += append_number_line(data + used, "Threads:\t",
                                   process.threads, "\n");
        used += append_number_line(data + used, "VmSize:\t",
                                   process.virtual_bytes / 1024U, " kB\n");
        used += append_number_line(data + used, "VmLck:\t", process.locked_bytes / 1024U, " kB\n");
        used += append_number_line(data + used, "VmRSS:\t",
                                   process.resident_pages *
                                      (BOAROS_PAGE_SIZE / 1024U), " kB\n");
        /* 当前没有 swap 后端，驻留页不会换出到交换设备。 */
        used += append_number_line(data + used, "VmSwap:\t", 0U, " kB\n");
        used += append_number_line(data+used,"SigQ:\t",process.signal_queued,"/");
        used += append_number_line(data+used,"",process.signal_queue_limit,"\n");
        const char *mask_names[] = {"SigPnd:\t", "ShdPnd:\t", "SigBlk:\t", "SigIgn:\t", "SigCgt:\t"};
        const uint64_t masks[] = {process.signal_pending, process.signal_shared_pending,
            process.signal_blocked, process.signal_ignored, process.signal_caught};
        for (unsigned i = 0; i < 5U; i++) {
            size_t label = strlen(mask_names[i]);
            memcpy(data + used, mask_names[i], label); used += label;
            for (unsigned digit = 16U; digit; digit--)
                data[used++] = "0123456789abcdef"[(masks[i] >> ((digit - 1U) * 4U)) & 15U];
            data[used++] = '\n';
        }
        const uint32_t ids[8]={cred->uid,cred->euid,cred->suid,cred->fsuid,
            cred->gid,cred->egid,cred->sgid,cred->fsgid};
        const struct kernel_credentials *reader=kernel_credentials_current();
        for(unsigned i=0;i<8;i++)used+=append_number_line(data+used,
            i==0?"Uid:\t":i==4?"Gid:\t":"",kernel_credentials_visible_id(reader,ids[i],i>=4),i%4==3?"\n":"\t");
        memcpy(data+used,"Groups:\t",8);used+=8;
        if(cred->groups)for(unsigned i=0;i<cred->groups->count;i++)
            used+=append_number_line(data+used,"",kernel_credentials_visible_id(reader,cred->groups->ids[i],1)," ");
        data[used++]='\n';
        const char *cap_names[]={"CapInh:\t","CapPrm:\t","CapEff:\t","CapBnd:\t","CapAmb:\t"};
        const uint64_t caps[]={cred->inheritable,cred->permitted,cred->effective,cred->bounding,cred->ambient};
        for(unsigned i=0;i<5;i++) {
            size_t label=strlen(cap_names[i]);memcpy(data+used,cap_names[i],label);used+=label;
            for(unsigned d=16;d;d--)data[used++]="0123456789abcdef"[(caps[i]>>((d-1)*4))&15];
            data[used++]='\n';
        }
        used+=append_number_line(data+used,"NoNewPrivs:\t",process.no_new_privs,"\n");
    }
    if (used >= capacity) __builtin_trap();
    data[used] = '\0';
    *buffer = data;
    *length = used;
    return 0;
}

static size_t proc_hex(char *text, uint64_t value, unsigned width)
{
    unsigned digits = 1;
    for (uint64_t rest = value >> 4; rest; rest >>= 4) digits++;
    if (digits < width) digits = width;
    for (unsigned i = 0; i < digits; i++)
        text[i] = "0123456789abcdef"[(value >> ((digits - i - 1U) * 4U)) & 15U];
    return digits;
}

/* Fourteen 16-byte labels, up to 20 digits and " kB\n" per field, then flags. */
#define PROC_SMAP_LINE_BUDGET (14U * 40U + 96U)
static size_t proc_smap_fields(char *text,const struct kernel_mm_proc_map *row,
    const struct kernel_mm_proc_smap *stats)
{
    bool huge=row->kind==KERNEL_VMA_KIND_HUGETLB_PRIVATE ||
              row->kind==KERNEL_VMA_KIND_HUGETLB_SHARED;
    uint64_t page=huge?ARCH_MMU_HUGE_SIZE:BOAROS_PAGE_SIZE;
    size_t n=append_kib(text,"Size:           ",row->end-row->start);
    n+=append_kib(text+n,"KernelPageSize: ",page);
    n+=append_kib(text+n,"MMUPageSize:    ",page);
    n+=append_kib(text+n,"Rss:            ",stats->resident);
    n+=append_kib(text+n,"Pss:            ",stats->pss);
    n+=append_kib(text+n,"Pss_Dirty:      ",stats->pss_dirty);
    n+=append_kib(text+n,"Shared_Clean:   ",stats->shared_clean);
    n+=append_kib(text+n,"Shared_Dirty:   ",stats->shared_dirty);
    n+=append_kib(text+n,"Private_Clean:  ",stats->private_clean);
    n+=append_kib(text+n,"Private_Dirty:  ",stats->private_dirty);
    /* ELF boundary pages can combine file bytes and zero-fill and lack
     * per-leaf provenance. Omit that breakdown instead of guessing. */
    if(row->kind!=KERNEL_VMA_KIND_ELF_PRIVATE)
        n+=append_kib(text+n,"Anonymous:      ",stats->anonymous);
    n+=append_kib(text+n,"LazyFree:       ",stats->lazy_free);
    n+=append_kib(text+n,"AnonHugePages:  ",stats->anonymous_huge);
    n+=append_kib(text+n,"Swap:           ",stats->swapped);
    memcpy(text+n,"VmFlags: ",9);n+=9;
#define SMAP_FLAG(condition, name) do { if(condition){memcpy(text+n,name " ",3);n+=3;} } while(0)
    SMAP_FLAG(row->permissions&KERNEL_MM_READ,"rd");
    SMAP_FLAG(row->permissions&KERNEL_MM_WRITE,"wr");
    SMAP_FLAG(row->permissions&KERNEL_MM_EXECUTE,"ex");
    SMAP_FLAG(row->shared,"sh");
    SMAP_FLAG(stats->maximum_permissions&KERNEL_MM_READ,"mr");
    SMAP_FLAG(stats->maximum_permissions&KERNEL_MM_WRITE,"mw");
    SMAP_FLAG(stats->maximum_permissions&KERNEL_MM_EXECUTE,"me");
    SMAP_FLAG(row->shared,"ms");
    SMAP_FLAG(row->flags&KERNEL_VMA_GROWSDOWN,"gd");
    SMAP_FLAG(row->flags&KERNEL_VMA_LOCKED,"lo");
    SMAP_FLAG(row->flags&KERNEL_VMA_RANDOM_READ,"rr");
    SMAP_FLAG(row->flags&KERNEL_VMA_DONTFORK,"dc");
    SMAP_FLAG(row->flags&KERNEL_VMA_LOCK_ONFAULT,"lf");
    SMAP_FLAG(huge,"ht");
    SMAP_FLAG(row->flags&KERNEL_VMA_WIPEONFORK,"wf");
    SMAP_FLAG(row->flags&KERNEL_VMA_DONTDUMP,"dd");
    SMAP_FLAG(row->flags&KERNEL_VMA_THP_ADVISE,"hg");
    SMAP_FLAG(row->flags&KERNEL_VMA_THP_DENY,"nh");
    SMAP_FLAG(row->flags&KERNEL_VMA_USERFAULT_MISSING,"um");
    SMAP_FLAG(row->flags&KERNEL_VMA_DROPPABLE,"dp");
#if defined(BOAROS_ARCH_AARCH64)
    SMAP_FLAG(row->permissions&KERNEL_MM_BTI,"bt");
    SMAP_FLAG(row->permissions&KERNEL_MM_MTE,"mt");
    SMAP_FLAG(row->permissions&KERNEL_MM_GCS,"ss");
#endif
#undef SMAP_FLAG
    text[n++]='\n';
    return n;
}

static int proc_maps_snapshot(struct kernel_vfs_node *node,
    struct kernel_heap *heap, char **buffer, size_t *length)
{
    struct kernel_mm_proc_map *rows = 0;
    struct kernel_mm_proc_smap *details=NULL;
    uint32_t count = 0;
    int error = kernel_proc_maps_snapshot(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode), heap, &rows, &count,
        proc_inode_kind(node->inode)==PROC_PID_SMAPS_KIND?&details:NULL);
    if (error) return error;
    char *data = 0, *path_text = 0;
    size_t capacity = (size_t)count * (details?512U:80U) + 1U, used = 0;
    enum kernel_heap_status allocation = kernel_heap_allocate(heap, capacity, (void **)&data);
    if (allocation) { error = allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO; goto Finish; }
    if (count) {
        allocation = kernel_heap_allocate(heap, KERNEL_FS_PATH_MAX, (void **)&path_text);
        if (allocation) { error = allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO; goto Finish; }
    }
    const struct kernel_fs_context *fs = 0;
    if (count && kernel_task_fs_context_borrow(kernel_task_current(), &fs)) {
        error = -KERNEL_ENOENT; goto Finish;
    }
    for (uint32_t i = 0; i < count; i++) {
        struct kernel_mm_proc_map *row = &rows[i];
        struct kernel_vfs_stat stat = {0};
        const char *name = "";
        if(row->file && kernel_open_file_kind(row->file)==KERNEL_OPEN_FILE_KIND_BPF){
            error=kernel_open_file_pseudo_stat(row->file,&stat);if(error)goto Finish;
            name=kernel_bpf_fd_name(row->file);if(!name){error=-KERNEL_EIO;goto Finish;}
        } else if (row->file && kernel_open_file_kind(row->file) == KERNEL_OPEN_FILE_KIND_SECRETMEM) {
            error = kernel_open_file_pseudo_stat(row->file, &stat);
            if (error) goto Finish;
            name = "/secretmem (deleted)";
        } else if (row->file && kernel_open_file_kind(row->file) == KERNEL_OPEN_FILE_KIND_IO_URING) {
            error = kernel_open_file_pseudo_stat(row->file, &stat);
            if (error) goto Finish;
            name = "anon_inode:[io_uring]";
        }else if (row->file) {
            const struct kernel_vfs_file *file = kernel_open_file_vfs_borrow(row->file);
            struct kernel_vfs_path *path = kernel_open_file_path(row->file);
            if (!file || !path) { error = -KERNEL_EIO; goto Finish; }
            error = kernel_vfs_fstat(file, &stat);
            if (error) goto Finish;
            /* OFD引用固定真实后备，路径格式化不占有MM gate。 */
            {
                KERNEL_FS_PATHS(paths, fs);
                error = kernel_vfs_path_link_string(path, paths.root, path_text, KERNEL_FS_PATH_MAX);
            }
            if (error) goto Finish;
            name = path_text;
        } else if (row->role == KERNEL_VMA_ROLE_HEAP) name = "[heap]";
        else if (row->role == KERNEL_VMA_ROLE_STACK) name = "[stack]";
        else if (row->role == KERNEL_VMA_ROLE_VDSO) name = "[vdso]";
        else if (row->role == KERNEL_VMA_ROLE_VVAR) name = "[vvar]";
        char header[128];
        size_t part = proc_hex(header, row->start, 8);
        header[part++] = '-'; part += proc_hex(header + part, row->end, 8);
        header[part++] = ' ';
        header[part++] = row->permissions & KERNEL_MM_READ ? 'r' : '-';
        header[part++] = row->permissions & KERNEL_MM_WRITE ? 'w' : '-';
        header[part++] = row->permissions & KERNEL_MM_EXECUTE ? 'x' : '-';
        header[part++] = row->shared ? 's' : 'p';
        header[part++] = ' '; part += proc_hex(header + part, row->offset, 8);
        header[part++] = ' ';
        uint32_t major = ((stat.dev >> 8) & 0xfff) | ((stat.dev >> 32) & 0xfffff000);
        uint32_t minor = (stat.dev & 0xff) | ((stat.dev >> 12) & 0xffffff00);
        part += proc_hex(header + part, major, 2);
        header[part++] = ':'; part += proc_hex(header + part, minor, 2);
        header[part++] = ' '; part += decimal(header + part, stat.ino);
        header[part++] = ' ';
        if (*name) while (part < 73U) header[part++] = ' ';
        size_t name_length = strlen(name), escaped = name_length;
        for (size_t j = 0; j < name_length; j++) if (name[j] == '\n') escaped += 3U;
        size_t needed = used + part + escaped + 2U + (details?PROC_SMAP_LINE_BUDGET:0);
        if (needed > capacity) {
            size_t grown = capacity;
            while (grown < needed) {
                if (grown > SIZE_MAX / 2U) { error = -KERNEL_EOVERFLOW; goto Finish; }
                grown *= 2U;
            }
            char *replacement = 0;
            allocation = kernel_heap_allocate(heap, grown, (void **)&replacement);
            if (allocation) { error = allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO; goto Finish; }
            memcpy(replacement, data, used); kernel_heap_release(heap, data);
            data = replacement; capacity = grown;
        }
        memcpy(data + used, header, part); used += part;
        for (size_t j = 0; j < name_length; j++) {
            if (name[j] == '\n') { memcpy(data + used, "\\012", 4); used += 4; }
            else data[used++] = name[j];
        }
        data[used++] = '\n';
        if(details)used+=proc_smap_fields(data+used,row,&details[i]);
    }
    data[used] = 0; *buffer = data; *length = used; data = 0;
Finish:
    if (path_text) kernel_heap_release(heap, path_text);
    if (data) kernel_heap_release(heap, data);
    for (uint32_t i = 0; i < count; i++)
        if (rows[i].file && kernel_open_file_release(&rows[i].file)) __builtin_trap();
    if (rows) kernel_heap_release(heap, rows);
    return error;
}

static size_t proc_number_column(char *text, uint64_t value, unsigned width,
                              unsigned base, unsigned spaces, int negative)
{
    char digits[24];
    unsigned count = 0;
    do { digits[count++] = (char)('0' + value % base); value /= base; } while (value);
    size_t used = 0;
    while (spaces--) text[used++] = ' ';
    for (unsigned n = count + (unsigned)negative; n < width; n++) text[used++] = ' ';
    if (negative) text[used++] = '-';
    while (count) text[used++] = digits[--count];
    return used;
}

static size_t proc_ipc_row(uint64_t inode, struct kernel_namespace *ns,struct kernel_pid_registry *view,uint32_t *cursor, char *line)
{
    union {
        struct kernel_msqid64_ds msg;
        struct kernel_semid64_ds sem;
        struct kernel_shmid64_ds shm;
    } row = {0};
    int32_t id;
    uint64_t rss = 0,swap = 0;
    int found = inode == PROC_SYSVIPC_MSG_INODE ? kernel_msg_proc_next(ns,view,cursor, &id, &row.msg) :
        inode == PROC_SYSVIPC_SEM_INODE ? kernel_sem_proc_next(ns,cursor, &id, &row.sem) :
        kernel_shm_proc_next(ns,view,cursor, &id, &row.shm, &rss,&swap);
    if (!found) return 0;
    const struct kernel_ipc64_perm *permission = inode == PROC_SYSVIPC_MSG_INODE
        ? &row.msg.msg_perm : inode == PROC_SYSVIPC_SEM_INODE ? &row.sem.sem_perm : &row.shm.shm_perm;
    size_t used = 0;
#define IPC_COLUMN(value, width, base, spaces) \
    (used += proc_number_column(line + used, (uint64_t)(value), width, base, spaces, 0))
    int64_t key = permission->key;
    used += proc_number_column(line, (uint64_t)(key < 0 ? -key : key), 10, 10, 0, key < 0);
    IPC_COLUMN((uint32_t)id, 10, 10, 1);
    IPC_COLUMN(permission->mode, 4, 8, 2);
    if (inode == PROC_SYSVIPC_MSG_INODE) {
        IPC_COLUMN(row.msg.msg_cbytes, 10, 10, 2);
        IPC_COLUMN(row.msg.msg_qnum, 10, 10, 1);
        IPC_COLUMN((uint32_t)row.msg.msg_lspid, 5, 10, 1);
        IPC_COLUMN((uint32_t)row.msg.msg_lrpid, 5, 10, 1);
    } else if (inode == PROC_SYSVIPC_SEM_INODE) {
        IPC_COLUMN(row.sem.sem_nsems, 10, 10, 1);
    } else {
        IPC_COLUMN(row.shm.shm_segsz, 21, 10, 1);
        IPC_COLUMN((uint32_t)row.shm.shm_cpid, 5, 10, 1);
        IPC_COLUMN((uint32_t)row.shm.shm_lpid, 5, 10, 1);
        IPC_COLUMN(row.shm.shm_nattch, 5, 10, 2);
    }
    IPC_COLUMN(permission->uid, 5, 10, 1);
    IPC_COLUMN(permission->gid, 5, 10, 1);
    IPC_COLUMN(permission->cuid, 5, 10, 1);
    IPC_COLUMN(permission->cgid, 5, 10, 1);
    if (inode == PROC_SYSVIPC_MSG_INODE) {
        IPC_COLUMN(row.msg.msg_stime, 10, 10, 1);
        IPC_COLUMN(row.msg.msg_rtime, 10, 10, 1);
        IPC_COLUMN(row.msg.msg_ctime, 10, 10, 1);
    } else if (inode == PROC_SYSVIPC_SEM_INODE) {
        IPC_COLUMN(row.sem.sem_otime, 10, 10, 1);
        IPC_COLUMN(row.sem.sem_ctime, 10, 10, 1);
    } else {
        IPC_COLUMN(row.shm.shm_atime, 10, 10, 1);
        IPC_COLUMN(row.shm.shm_dtime, 10, 10, 1);
        IPC_COLUMN(row.shm.shm_ctime, 10, 10, 1);
        IPC_COLUMN(rss, 21, 10, 1);
        IPC_COLUMN(swap, 21, 10, 1);
    }
#undef IPC_COLUMN
    line[used++] = '\n';
    /* Native 64-bit fields, including maximal UID/time/RSS values, fit 384B. */
    if (used >= 384U) __builtin_trap();
    return used;
}

static int proc_sysvipc_snapshot(uint64_t inode,struct kernel_namespace *ns,struct kernel_pid_registry *view,struct kernel_heap *heap,
                                  char **buffer, size_t *length)
{
    if(!ns || ns->type!=KERNEL_NS_IPC)__builtin_trap();
    const char *header = inode == PROC_SYSVIPC_MSG_INODE
        ? "       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n"
        : inode == PROC_SYSVIPC_SEM_INODE
        ? "       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n"
        : "       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime                   rss                  swap\n";
    size_t capacity = BOAROS_PAGE_SIZE, used = strlen(header);
    char *data = 0;
    enum kernel_heap_status status = kernel_heap_allocate(heap, capacity, (void **)&data);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    memcpy(data, header, used);
    uint32_t cursor = 0;
    char line[384];
    size_t part;
    /* Each iterator copies one row while its actual state is protected. Text
     * allocation and formatting hold no IPC lock or object reference. */
    while ((part = proc_ipc_row(inode,ns,view,&cursor, line))) {
        if (used + part + 1U > capacity) {
            char *replacement = 0;
            status = kernel_heap_allocate(heap, capacity * 2U, (void **)&replacement);
            if (status != KERNEL_HEAP_STATUS_OK) {
                kernel_heap_release(heap, data);
                return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
            }
            memcpy(replacement, data, used);
            kernel_heap_release(heap, data);
            data = replacement;
            capacity *= 2U;
        }
        memcpy(data + used, line, part);
        used += part;
    }
    data[used] = 0;
    *buffer = data;
    *length = used;
    return 0;
}

static int proc_fdinfo_snapshot(struct kernel_vfs_node *node,struct kernel_heap *heap,
    char **buffer,size_t *length)
{
    struct kernel_proc_fdinfo info;
    int error=kernel_proc_fdinfo_snapshot_in(((struct procfs_mount *)node->instance->backend_data)->pid_view,proc_inode_pid(node->inode),proc_resource_identity(node->inode),
        proc_inode_fd(node->inode),&info);
    if(error)return error;
    char *data=0;
    enum kernel_heap_status allocation=kernel_heap_allocate(heap,256+info.namespace_count*12U+info.extra_length,(void **)&data);
    if (allocation) {
        if (info.notification && kernel_open_file_release(&info.notification)) __builtin_trap();
        return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    }
    size_t used=append_number_line(data,"pos:\t",info.position,"\n");
    memcpy(data+used,"flags:\t",7);used+=7;
    char octal[24];unsigned n=0;uint64_t flags=info.flags;
    do{octal[n++]=(char)('0'+(flags&7U));flags>>=3;}while(flags);
    data[used++]='0';while(n)data[used++]=octal[--n];data[used++]='\n';
    used+=append_number_line(data+used,"mnt_id:\t",info.mount_id,"\n");
    used+=append_number_line(data+used,"ino:\t",info.inode,"\n");
    if(info.pidfd) {
        const char *labels[]={"Pid:\t","NSpid:\t"};
        for(unsigned i=0;i<2;i++) {
            size_t part=strlen(labels[i]);memcpy(data+used,labels[i],part);used+=part;
            if(info.pid<0)data[used++]='-';
            used+=decimal(data+used,(uint32_t)(info.pid<0?-info.pid:info.pid));
            if (i == 1 && info.namespace_count > 1)
                for (unsigned n = 1; n < info.namespace_count; n++) {
                    data[used++]='\t';
                    used+=decimal(data+used,info.namespace_ids[n]);
                }
            data[used++]='\n';
        }
    }
    if(info.extra_length){memcpy(data+used,info.extra,info.extra_length);used+=info.extra_length;}
    if (info.notification) {
        if (kernel_open_file_kind(info.notification) == KERNEL_OPEN_FILE_KIND_INOTIFY)
            error = kernel_inotify_fdinfo(info.notification, heap, &data, &used);
        else error = kernel_fanotify_fdinfo(info.notification, heap, &data, &used);
        if (kernel_open_file_release(&info.notification)) __builtin_trap();
        if (error) {
            kernel_heap_release(heap, data);
            return error;
        }
    }
    data[used]=0;*buffer=data;*length=used;return 0;
}

static size_t proc_route_row(char *out, const struct kernel_socket_interface *s,
                             uint32_t destination, uint32_t gateway, uint32_t mask)
{
    size_t used = strlen(s->name);
    memcpy(out, s->name, used); out[used++] = '\t';
    used += proc_hex(out + used, destination, 8); out[used++] = '\t';
    used += proc_hex(out + used, gateway, 8);
    const char *flags = gateway ? "\t0003\t0\t0\t0\t" : "\t0001\t0\t0\t0\t";
    size_t part = strlen(flags); memcpy(out + used, flags, part); used += part;
    used += proc_hex(out + used, mask, 8);
    const char suffix[] = "\t0\t0\t0\n";
    memcpy(out + used, suffix, sizeof(suffix) - 1U);
    return used + sizeof(suffix) - 1U;
}

static int proc_route_snapshot(struct kernel_heap *heap, char **buffer, size_t *length)
{
    const char header[] = "Iface\tDestination\tGateway\tFlags\tRefCnt\tUse\tMetric\tMask\tMTU\tWindow\tIRTT\n";
    char *data = 0;
    enum kernel_heap_status status = kernel_heap_allocate(heap, 1024U, (void **)&data);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    size_t used = sizeof(header) - 1U;
    memcpy(data, header, used);
    for (uint32_t i = 0;; i++) {
        struct kernel_socket_interface s;
        int result = kernel_socket_interface_nth(kernel_netns_current(),i,&s);
        if (result == -KERNEL_ENODEV) break;
        if (result) { kernel_heap_release(heap, data); return result; }
        if (!(s.flags & 1U) || !s.address) continue;
        if (used + 160U >= 1024U) { kernel_heap_release(heap, data); return -KERNEL_ENOSPC; }
        if (s.default_route) used += proc_route_row(data + used, &s, 0, s.gateway, 0);
        if (!(s.flags & 8U))
            used += proc_route_row(data + used, &s, s.address & s.netmask, 0, s.netmask);
    }
    data[used] = 0; *buffer = data; *length = used;
    return 0;
}

static int proc_io_snapshot(struct kernel_vfs_node *node, struct kernel_heap *heap,
    char **buffer, size_t *length)
{
    struct kernel_proc_io_counters counters;
    int error = kernel_proc_io_snapshot(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode), &counters);
    if (error) return error;
    char *data;
    if (kernel_heap_allocate(heap, 256U, (void **)&data)) return -KERNEL_ENOMEM;
    size_t used = append_number_line(data, "rchar: ", counters.rchar, "\n");
    used += append_number_line(data + used, "wchar: ", counters.wchar, "\n");
    used += append_number_line(data + used, "syscr: ", counters.syscr, "\n");
    used += append_number_line(data + used, "syscw: ", counters.syscw, "\n");
    used += append_number_line(data + used, "read_bytes: ", counters.read_bytes, "\n");
    used += append_number_line(data + used, "write_bytes: ", counters.write_bytes, "\n");
    used += append_number_line(data + used, "cancelled_write_bytes: ", counters.cancelled_write_bytes, "\n");
    *buffer = data;
    *length = used;
    return 0;
}

#if !defined(BOAROS_ARCH_LOONGARCH) && !defined(BOAROS_ARCH_AARCH64)
static size_t proc_cpuinfo_riscv_isa(char *text, const char *label, uint64_t extensions)
{
    static const struct {
        unsigned bit;
        const char *name;
    } suffixes[] = {
        {RISCV_HWPROBE_FD, "fd"}, {RISCV_HWPROBE_C, "c"}, {RISCV_HWPROBE_V, "v"},
        {RISCV_HWPROBE_ZICBOZ, "_zicboz"}, {0, "_zicsr_zifencei"},
        {RISCV_HWPROBE_ZBA, "_zba"}, {RISCV_HWPROBE_ZBB, "_zbb"},
        {RISCV_HWPROBE_ZBS, "_zbs"},
    };
    size_t used = strlen(label);
    memcpy(text, label, used);
    memcpy(text + used, "rv64ima", sizeof("rv64ima") - 1U);
    used += sizeof("rv64ima") - 1U;
    for (unsigned i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
        if (suffixes[i].bit && !(extensions & suffixes[i].bit))
            continue;
        size_t bytes = strlen(suffixes[i].name);
        memcpy(text + used, suffixes[i].name, bytes);
        used += bytes;
    }
    text[used++] = '\n';
    return used;
}
#endif

static int proc_cpuinfo_snapshot(struct kernel_heap *heap, char **buffer, size_t *length)
{
    const struct kernel_cpu *online[BOAROS_MAX_CPUS] = {0};
#if BOAROS_MAX_CPUS > 1
    unsigned count = 0;
    for (unsigned i = 0; i < kernel_cpu_get_boot_count(); i++) {
        const struct kernel_cpu *cpu = arch_smp_cpu(i);
        if (cpu && kernel_cpu_online(cpu)) {
            online[i] = cpu;
            count++;
        }
    }
#else
    unsigned count = 1;
    online[0] = kernel_cpu_current();
#endif

    /* Each record has two decimal uint64_t fields and bounded text. */
#if defined(BOAROS_ARCH_LOONGARCH)
    static const char isa[] = "ISA\t\t\t: loongarch64\n";
    const size_t record_max = 2U * 20U + sizeof("processor\t\t: \nglobal_id\t\t: \n\n") +
        sizeof(isa);
#elif defined(BOAROS_ARCH_AARCH64)
    static const struct { uint64_t bit; const char *name; unsigned word; } features[] = {
        {AARCH64_HWCAP_FP, " fp", 0}, {AARCH64_HWCAP_ASIMD, " asimd", 0},
        {AARCH64_HWCAP_AES, " aes", 0}, {AARCH64_HWCAP_PMULL, " pmull", 0},
        {AARCH64_HWCAP_SHA1, " sha1", 0}, {AARCH64_HWCAP_SHA2, " sha2", 0},
        {AARCH64_HWCAP_CRC32, " crc32", 0}, {AARCH64_HWCAP_ATOMICS, " atomics", 0},
        {AARCH64_HWCAP_CPUID, " cpuid", 0}, {AARCH64_HWCAP_SVE, " sve", 0},
        {AARCH64_HWCAP_PACA, " paca", 0}, {AARCH64_HWCAP_PACG, " pacg", 0},
        {AARCH64_HWCAP_GCS, " gcs", 0},
        {AARCH64_HWCAP2_SVE2, " sve2", 1}, {AARCH64_HWCAP2_SVEAES, " sveaes", 1},
        {AARCH64_HWCAP2_SVEPMULL, " svepmull", 1}, {AARCH64_HWCAP2_SVEBITPERM, " svebitperm", 1},
        {AARCH64_HWCAP2_SVESHA3, " svesha3", 1}, {AARCH64_HWCAP2_SVESM4, " svesm4", 1},
        {AARCH64_HWCAP2_SVEI8MM, " svei8mm", 1}, {AARCH64_HWCAP2_SVEF32MM, " svef32mm", 1},
        {AARCH64_HWCAP2_SVEF64MM, " svef64mm", 1}, {AARCH64_HWCAP2_SVEBF16, " svebf16", 1},
        {AARCH64_HWCAP2_BTI, " bti", 1}, {AARCH64_HWCAP2_MTE, " mte", 1},
        {AARCH64_HWCAP2_SVE_EBF16, " sveebf16", 1}, {AARCH64_HWCAP2_SVE2P1, " sve2p1", 1},
        {AARCH64_HWCAP2_SVE_B16B16, " sveb16b16", 1},
        {AARCH64_HWCAP2_SME, " sme", 1}, {AARCH64_HWCAP2_SME2, " sme2", 1},
        {AARCH64_HWCAP2_SME2P1, " sme2p1", 1}, {AARCH64_HWCAP2_SME_FA64, " smefa64", 1},
        {AARCH64_HWCAP2_SME_I16I64, " smei16i64", 1}, {AARCH64_HWCAP2_SME_F64F64, " smef64f64", 1},
        {AARCH64_HWCAP2_SME_I8I32, " smei8i32", 1}, {AARCH64_HWCAP2_SME_F16F32, " smef16f32", 1},
        {AARCH64_HWCAP2_SME_B16F32, " smeb16f32", 1}, {AARCH64_HWCAP2_SME_F32F32, " smef32f32", 1},
        {AARCH64_HWCAP2_SME_I16I32, " smei16i32", 1}, {AARCH64_HWCAP2_SME_BI32I32, " smebi32i32", 1},
        {AARCH64_HWCAP2_SME_B16B16, " smeb16b16", 1}, {AARCH64_HWCAP2_SME_F16F16, " smef16f16", 1},
        {AARCH64_HWCAP2_SME_LUTV2, " smelutv2", 1},
        {AARCH64_HWCAP2_MOPS, " mops", 1},
        {AARCH64_HWCAP_F8MM8, " f8mm8", 0}, {AARCH64_HWCAP_F8MM4, " f8mm4", 0},
        {AARCH64_HWCAP2_FPMR, " fpmr", 1}, {AARCH64_HWCAP2_F8CVT, " f8cvt", 1},
        {AARCH64_HWCAP2_F8FMA, " f8fma", 1}, {AARCH64_HWCAP2_F8DP4, " f8dp4", 1},
        {AARCH64_HWCAP2_F8DP2, " f8dp2", 1}, {AARCH64_HWCAP2_F8E4M3, " f8e4m3", 1},
        {AARCH64_HWCAP2_F8E5M2, " f8e5m2", 1}, {AARCH64_HWCAP2_SME_F8F16, " smef8f16", 1},
        {AARCH64_HWCAP2_SME_F8F32, " smef8f32", 1}, {AARCH64_HWCAP2_SME_SF8FMA, " smesf8fma", 1},
        {AARCH64_HWCAP2_SME_SF8DP4, " smesf8dp4", 1}, {AARCH64_HWCAP2_SME_SF8DP2, " smesf8dp2", 1},
    };
    static const char feature_label[] = "Features\t:";
    static const char architecture[] = "\nCPU architecture: 8\n";
    static const struct { const char *label; unsigned shift, width; } fields[] = {
        {"CPU implementer\t: 0x", 24, 2}, {"CPU variant\t: 0x", 20, 1}, {"CPU part\t: 0x", 4, 3},
    };
    uint64_t caps[] = {aarch64_user_hwcap(), aarch64_user_hwcap2()};
    size_t record_max = 256; /* Header, processor number and identification fields. */
    for (unsigned i = 0; i < sizeof(features) / sizeof(features[0]); ++i)
        if (caps[features[i].word] & features[i].bit) record_max += strlen(features[i].name);
#else
    static const char mmu[] = "mmu\t\t: sv39\n";
    static const char *const id_labels[] = {"mvendorid\t: 0x", "marchid\t\t: 0x", "mimpid\t\t: 0x"};
    const size_t record_max = 2U * 20U + 3U * 16U + sizeof(
        "processor\t: \nhart\t\t: \nisa\t\t: \nmvendorid\t: 0x\nmarchid\t\t: 0x\nmimpid\t\t: 0x\n"
        "hart isa\t: \n\n") + sizeof(mmu) + 2U * sizeof(
        "rv64imafdcv_zicboz_zicsr_zifencei_zba_zbb_zbs");
    uint64_t common = UINT64_MAX;
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++) {
        if (online[i])
            common &= riscv_hwprobe_get_cpu_info(i)->extensions;
    }
#endif
    char *data = NULL;
    enum kernel_heap_status status = kernel_heap_allocate(heap, count * record_max + 1U,
                                                          (void **)&data);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;

    size_t used = 0;
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++) {
        if (!online[i])
            continue;
#if defined(BOAROS_ARCH_LOONGARCH)
        used += append_number_line(data + used, "processor\t\t: ", i, "\n");
        used += append_number_line(data + used, "global_id\t\t: ", online[i]->hardware_id, "\n");
        memcpy(data + used, isa, sizeof(isa) - 1U);
        used += sizeof(isa) - 1U;
#elif defined(BOAROS_ARCH_AARCH64)
        uint32_t midr = aarch64_cpu_midr(i);
        used += append_number_line(data + used, "processor\t: ", i, "\n");
        memcpy(data + used, feature_label, sizeof(feature_label) - 1U);
        used += sizeof(feature_label) - 1U;
        for (unsigned feature = 0; feature < sizeof(features) / sizeof(features[0]); ++feature) {
            if (!(caps[features[feature].word] & features[feature].bit)) continue;
            size_t bytes = strlen(features[feature].name);
            memcpy(data + used, features[feature].name, bytes);
            used += bytes;
        }
        memcpy(data + used, architecture, sizeof(architecture) - 1U);
        used += sizeof(architecture) - 1U;
        for (unsigned field = 0; field < sizeof(fields) / sizeof(fields[0]); ++field) {
            size_t bytes = strlen(fields[field].label);
            unsigned width = fields[field].width;
            memcpy(data + used, fields[field].label, bytes);
            used += bytes;
            used += proc_hex(data + used, (midr >> fields[field].shift) & ((1U << (4 * width)) - 1), width);
            data[used++] = '\n';
        }
        used += append_number_line(data + used, "CPU revision\t: ", midr & 15U, "\n");
#else
        const struct riscv_hwprobe_cpu_info *info = riscv_hwprobe_get_cpu_info(i);
        used += append_number_line(data + used, "processor\t: ", i, "\n");
        used += append_number_line(data + used, "hart\t\t: ", online[i]->hardware_id, "\n");
        used += proc_cpuinfo_riscv_isa(data + used, "isa\t\t: ", common);
        memcpy(data + used, mmu, sizeof(mmu) - 1U);
        used += sizeof(mmu) - 1U;
        if (info->ids_valid) {
            for (unsigned j = 0; j < sizeof(id_labels) / sizeof(id_labels[0]); j++) {
                size_t bytes = strlen(id_labels[j]);
                memcpy(data + used, id_labels[j], bytes);
                used += bytes;
                used += proc_hex(data + used, info->ids[j], 0);
                data[used++] = '\n';
            }
        }
        used += proc_cpuinfo_riscv_isa(data + used, "hart isa\t: ", info->extensions);
#endif
        data[used++] = '\n';
    }
    data[used] = '\0';
    *buffer = data;
    *length = used;
    return 0;
}

static size_t proc_cpu_stat_row(char *text, const struct kernel_cpu_statistics *cpu, int index)
{
    memcpy(text, "cpu", 3);
    size_t used = 3;
    if (index >= 0) used += decimal(text + used, (unsigned)index);
    else text[used++] = ' ';
    /* BoarOS tracks time spent running idle tasks and IRQ handlers directly.
     * I/O-wait time, softirq, steal, guest and guest_nice have no time provider. */
    const uint64_t ticks[] = {
        cpu->ticks[KERNEL_CPU_TIME_USER], cpu->ticks[KERNEL_CPU_TIME_NICE],
        cpu->ticks[KERNEL_CPU_TIME_SYSTEM], cpu->ticks[KERNEL_CPU_TIME_IDLE],
        0, cpu->ticks[KERNEL_CPU_TIME_IRQ], 0, 0, 0, 0,
    };
    for (unsigned i = 0; i < sizeof(ticks) / sizeof(ticks[0]); i++) {
        text[used++] = ' ';
        /* Linux USER_HZ is 100 on both BoarOS architectures. */
        used += decimal(text + used, kernel_time_ticks_to_ns(ticks[i]) / UINT64_C(10000000));
    }
    text[used++] = '\n';
    return used;
}

static int proc_system_stat_snapshot(struct kernel_heap *heap, char **buffer, size_t *length)
{
    enum { ROW_BYTES = 3 + 20 + 10 * 21 + 1, SUMMARY_BYTES = 256 };
    struct kernel_cpu_statistics records[BOAROS_MAX_CPUS];
    struct kernel_cpu_statistics total = {0};
    unsigned online = kernel_cpu_statistics_snapshot(records);
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++) {
        if (!(online & (1U << i))) continue;
        for (unsigned t = 0; t < KERNEL_CPU_TIME_COUNT; t++)
            total.ticks[t] += records[i].ticks[t];
        total.interrupts += records[i].interrupts;
        total.switches += records[i].switches;
        total.tasks += records[i].tasks;
    }
    uint64_t runnable, blocked;
    kernel_scheduler_task_statistics(&runnable, &blocked);
    char *data;
    if (kernel_heap_allocate(heap, (BOAROS_MAX_CPUS + 1U) * ROW_BYTES + SUMMARY_BYTES,
            (void **)&data)) return -KERNEL_ENOMEM;
    size_t used = proc_cpu_stat_row(data, &total, -1);
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++)
        if (online & (1U << i))
            used += proc_cpu_stat_row(data + used, &records[i], (int)i);

    /* The interrupt total includes local and external interrupts. There is no
     * global Linux IRQ-number table or separate software-interrupt subsystem. */
    used += append_number_line(data + used, "intr ", total.interrupts, "\n");
    used += append_number_line(data + used, "ctxt ", total.switches, "\n");
    used += append_number_line(data + used, "btime ",
        kernel_time_boot_realtime_offset() / UINT64_C(1000000000), "\n");
    used += append_number_line(data + used, "processes ", total.tasks, "\n");
    used += append_number_line(data + used, "procs_running ", runnable, "\n");
    used += append_number_line(data + used, "procs_blocked ", blocked, "\n");
    static const char softirq[] = "softirq 0 0 0 0 0 0 0 0 0 0 0\n";
    memcpy(data + used, softirq, sizeof(softirq));
    *buffer = data;
    *length = used + sizeof(softirq) - 1U;
    return 0;
}

static size_t proc_diskstats_row(char *text, const struct kernel_block_device *device)
{
    char name[32];
    uint64_t number = device->device_number;
    if (!kernel_block_device_name(number, name)) return 0;

    struct kernel_block_usage usage;
    uint64_t fields[KERNEL_BLOCK_STAT_FIELDS];
    kernel_block_usage_snapshot(device, &usage);
    kernel_block_stat_values(&usage, fields);

    uint64_t major = (number >> 8U) & UINT64_C(0xfff);
    uint64_t minor = (number & UINT64_C(0xff)) | ((number >> 12U) & UINT64_C(0xfff00));
    size_t used = decimal(text, major);
    text[used++] = ' ';
    used += decimal(text + used, minor);
    text[used++] = ' ';
    size_t name_bytes = strlen(name);
    memcpy(text + used, name, name_bytes);
    used += name_bytes;
    for (unsigned i = 0; i < KERNEL_BLOCK_STAT_FIELDS; i++) {
        text[used++] = ' ';
        used += decimal(text + used, fields[i]);
    }
    text[used++] = '\n';
    return used;
}

static int proc_diskstats_snapshot(struct kernel_heap *heap, char **buffer, size_t *length)
{
    /* A successful enumeration pins each registration and its immutable
     * number/generation. No registry protection is held when sampling or formatting. */
    struct kernel_block_device **devices = NULL;
    size_t count, capacity = 0;
    int error;
    while ((error = kernel_block_snapshot(devices, capacity, &count)) == -KERNEL_ENOSPC) {
        if (devices) kernel_heap_release(heap, devices);
        if (kernel_heap_allocate_zeroed(heap, count, sizeof(*devices), (void **)&devices))
            return -KERNEL_ENOMEM;
        capacity = count;
    }
    if (error) {
        if (devices) kernel_heap_release(heap, devices);
        return error;
    }

    enum { ROW_BYTES = 2 * 21 + 32 + KERNEL_BLOCK_STAT_FIELDS * 21 + 1 };
    size_t used = 0;
    char *data;
    if (count > (SIZE_MAX - 1U) / ROW_BYTES ||
        kernel_heap_allocate(heap, count * ROW_BYTES + 1U, (void **)&data)) {
        error = -KERNEL_ENOMEM;
    } else {
        for (size_t i = 0; i < count; i++)
            used += proc_diskstats_row(data + used, devices[i]);
        data[used] = 0;
        *buffer = data;
        *length = used;
    }
    for (size_t i = 0; i < count; i++) kernel_block_put(devices[i]);
    if (devices) kernel_heap_release(heap, devices);
    return error;
}

static size_t proc_key_user_row(char *line, const struct kernel_key_user_stats *row)
{
    size_t length = proc_number_column(line, row->uid, 5, 10, 0, 0);
    line[length++] = ':';
    length += proc_number_column(line + length, row->references, 5, 10, 1, 0);
    /* The key service publishes each referenced key already instantiated and charged. */
    const uint64_t values[] = {row->keys, row->keys, row->keys, row->max_keys, row->bytes, row->max_bytes};
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        line[length++] = i % 2U ? '/' : ' ';
        length += decimal(line + length, values[i]);
    }
    line[length++] = '\n';
    return length;
}

static int proc_key_users_snapshot(struct kernel_heap *heap, char **buffer, size_t *length)
{
    size_t capacity = 512, used = 0;
    char *data = NULL;
    enum kernel_heap_status status = kernel_heap_allocate(heap, capacity, (void **)&data);
    if (status) return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    struct kernel_key_user_stats rows[8];
    uint64_t cursor = 0;
    size_t count;
    while ((count = kernel_keys_user_stats_from(cursor, rows, sizeof(rows) / sizeof(rows[0])))) {
        for (size_t i = 0; i < count; ++i) {
            char line[112];
            size_t bytes = proc_key_user_row(line, &rows[i]);
            if (capacity - used <= bytes) {
                char *replacement = NULL;
                if (capacity > SIZE_MAX / 2U) {
                    kernel_heap_release(heap, data);
                    return -KERNEL_EOVERFLOW;
                }
                status = kernel_heap_allocate(heap, capacity * 2U, (void **)&replacement);
                if (status) {
                    kernel_heap_release(heap, data);
                    return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
                }
                memcpy(replacement, data, used);
                kernel_heap_release(heap, data);
                data = replacement;
                capacity *= 2U;
            }
            memcpy(data + used, line, bytes);
            used += bytes;
        }
        cursor = (uint64_t)rows[count - 1].uid + 1U;
    }
    data[used] = 0;
    *buffer = data;
    *length = used;
    return 0;
}

static int proc_snapshot(struct kernel_vfs_node *node, struct kernel_heap *heap,
                         struct kernel_namespace *ipc_namespace,struct kernel_pid_registry *ipc_pid_view,char **buffer, size_t *length)
{
#ifdef BOAROS_PROC_CONFIG
    if (node->inode == PROC_CONFIG_INODE) {
        enum kernel_heap_status status = kernel_heap_allocate(heap, sizeof(proc_config_gzip),
                                                              (void **)buffer);
        if (status != KERNEL_HEAP_STATUS_OK)
            return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        memcpy(*buffer, proc_config_gzip, sizeof(proc_config_gzip));
        *length = sizeof(proc_config_gzip);
        return 0;
    }
#endif
    if (proc_inode_kind(node->inode) == PROC_PID_IO_KIND)
        return proc_io_snapshot(node, heap, buffer, length);
    if (proc_inode_kind(node->inode) == PROC_PID_CGROUP_KIND || proc_inode_kind(node->inode) == PROC_TID_CGROUP_KIND)
        return kernel_proc_cgroup(proc_inode_pid(node->inode),proc_inode_identity(node->inode),
            proc_inode_is_thread(node->inode),heap,buffer,length);
    if (proc_inode_kind(node->inode) == PROC_PID_COMM_KIND || proc_inode_kind(node->inode) == PROC_TID_COMM_KIND) {
        char name[16];
        int error = kernel_proc_comm(proc_inode_pid(node->inode), proc_inode_identity(node->inode),
            proc_inode_is_thread(node->inode), name, 0);
        if (error) return error;
        size_t used = strlen(name);
        char *data = 0;
        enum kernel_heap_status status = kernel_heap_allocate(heap, used + 2U, (void **)&data);
        if (status) return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        memcpy(data, name, used);
        data[used++] = '\n';
        data[used] = 0;
        *buffer = data; *length = used;
        return 0;
    }

    if (node->inode == PROC_NET_ROUTE_INODE)
        return proc_route_snapshot(heap, buffer, length);
    if (node->inode == PROC_STAT_INODE)
        return proc_system_stat_snapshot(heap, buffer, length);
    if (node->inode == PROC_DISKSTATS_INODE)
        return proc_diskstats_snapshot(heap, buffer, length);
    if (node->inode == PROC_CPUINFO_INODE)
        return proc_cpuinfo_snapshot(heap, buffer, length);
    if (node->inode == PROC_KEY_USERS_INODE)
        return proc_key_users_snapshot(heap, buffer, length);
    if(node->inode>=(UINT64_C(1)<<30U) && proc_inode_kind(node->inode)==PROC_PID_FDINFO_KIND)
        return proc_fdinfo_snapshot(node,heap,buffer,length);
    if (node->inode == PROC_SYSVIPC_SHM_INODE || node->inode == PROC_SYSVIPC_SEM_INODE ||
        node->inode == PROC_SYSVIPC_MSG_INODE)
        return proc_sysvipc_snapshot(node->inode,ipc_namespace,ipc_pid_view,heap,buffer,length);
    if (proc_inode_kind(node->inode) == PROC_PID_MAPS_KIND ||
        proc_inode_kind(node->inode) == PROC_PID_SMAPS_KIND)
        return proc_maps_snapshot(node, heap, buffer, length);
#if BOAROS_COST_DIAGNOSTICS
    if (node->inode == PROC_MEMORY_STATS_INODE) {
        struct kernel_heap_statistics hs;
        uint64_t irq = arch_interrupt_save();
        kernel_heap_get_statistics(heap, &hs);
        uint64_t current = heap->page_allocator->total_pages - physical_page_available(heap->page_allocator);
        uint64_t peak = heap->page_allocator->allocated_peak_pages;
        arch_interrupt_restore(irq);
        char *data = 0;
        enum kernel_heap_status result = kernel_heap_allocate(heap, 256, (void **)&data);
        if (result != KERNEL_HEAP_STATUS_OK) return result == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        size_t used = append_number_line(data,"managed_current_bytes=",current * BOAROS_PAGE_SIZE,"\n");
        used += append_number_line(data+used,"managed_peak_bytes=",peak * BOAROS_PAGE_SIZE,"\n");
        used += append_number_line(data+used,"heap_current_bytes=",hs.current_pages * BOAROS_PAGE_SIZE,"\n");
        used += append_number_line(data+used,"heap_peak_bytes=",hs.peak_pages * BOAROS_PAGE_SIZE,"\n");
        if (used >= 256) __builtin_trap();
        data[used] = 0; *buffer = data; *length = used; return 0;
    }
    if (node->inode == PROC_NETWORK_STATS_INODE) {
        static const char *const keys[KERNEL_SOCKET_PROTOCOL_VALUES] = {
            "tcp_write_calls=","tcp_written_bytes=","tcp_xmit=","tcp_recv=","tcp_memerr=",
            "udp_xmit=","udp_recv=","udp_memerr=","heap_used=","heap_max=",
            "active_pcbs=","listen_pcbs=","segments=","udp_pcbs=","pbufs=","counter_bits=",
            "tcp_segment_peak=","pbuf_peak=","pbuf_pool_used=","pbuf_pool_peak=","tcp_active_peak=","tcp_listen_peak="
        };
        char *data=0;uint64_t values[KERNEL_SOCKET_PROTOCOL_VALUES];
        enum kernel_heap_status allocation=kernel_heap_allocate(heap,1024,(void **)&data);
        if (allocation != KERNEL_HEAP_STATUS_OK) return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        kernel_socket_protocol_snapshot(values);
        size_t used=0;
        for (unsigned i=0;i<KERNEL_SOCKET_PROTOCOL_VALUES;i++)
            used += append_number_line(data+used,keys[i],values[i],"\n");
        if (used>=1024) __builtin_trap();
        data[used]=0;*buffer=data;*length=used;return 0;
    }
    if (node->inode == PROC_COST_INODE) {
        char *data = 0;
        size_t capacity = kernel_cost_format_capacity();
        enum kernel_heap_status status = kernel_heap_allocate(heap, capacity, (void **)&data);
        if (status != KERNEL_HEAP_STATUS_OK) return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        uint64_t interrupts = arch_interrupt_save();
        int result = kernel_cost_format(data, capacity);
        arch_interrupt_restore(interrupts);
        if (result < 0) { kernel_heap_release(heap, data); return result; }
        *buffer = data; *length = (size_t)result;
        return 0;
    }
#endif
    if (proc_inode_kind(node->inode) == PROC_PID_STAT_KIND ||
        proc_inode_kind(node->inode) == PROC_PID_STATUS_KIND ||
        proc_inode_kind(node->inode) == PROC_TID_STAT_KIND ||
        proc_inode_kind(node->inode) == PROC_TID_STATUS_KIND)
        return proc_process_snapshot(node, heap, buffer, length);
    if (proc_inode_kind(node->inode) == PROC_PID_MOUNTS_KIND ||
        proc_inode_kind(node->inode)==PROC_PID_MOUNTINFO_KIND) {
        uint64_t identity = 0U;
        if (proc_inode_identity_current(node->inode,&identity) ||
            identity != proc_inode_identity(node->inode)) return -KERNEL_ENOENT;
        return proc_mounts_snapshot(node, heap, buffer, length);
    }
    if (node->inode != PROC_MEMINFO_INODE && node->inode!=PROC_SWAPS_INODE && node->inode != PROC_FILESYSTEMS_INODE &&
        node->inode != PROC_VERSION_INODE &&
        node->inode != PROC_UPTIME_INODE &&
        node->inode != PROC_PID_MAX_INODE && node->inode != PROC_THREADS_MAX_INODE) return -KERNEL_EINVAL;
    char *data = 0;
    enum kernel_heap_status status = kernel_heap_allocate(heap,
        node->inode==PROC_SWAPS_INODE?KERNEL_SWAP_REPORT_BYTES:1024U,(void **)&data);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    size_t used = 0U;
    if(node->inode==PROC_SWAPS_INODE)used=kernel_swap_report(data,KERNEL_SWAP_REPORT_BYTES);
    else if (node->inode==PROC_VERSION_INODE) {
        struct kernel_utsname name;
        kernel_uts_snapshot(kernel_uts_initial(),&name);
        const char *fields[]={name.sysname," version ",name.release," ",name.version,"\n"};
        for (size_t i=0;i<sizeof(fields)/sizeof(fields[0]);i++) {
            size_t length=strlen(fields[i]);
            memcpy(data+used,fields[i],length);
            used+=length;
        }
    } else if (node->inode == PROC_FILESYSTEMS_INODE) {
        int block;
        const char *type;
        for (size_t i=0;(type=kernel_mount_registered_type(i,&block));i++) {
            const char *prefix=block ? "\t" : "nodev\t";
            size_t prefix_length=strlen(prefix), type_length=strlen(type);
            size_t bytes=prefix_length+type_length+1;
            if (bytes>=1024U-used) {
                kernel_heap_release(heap,data);
                return -KERNEL_EOVERFLOW;
            }
            memcpy(data+used,prefix,prefix_length);
            memcpy(data+used+prefix_length,type,type_length);
            data[used+bytes-1]='\n';
            used+=bytes;
        }
    } else if (node->inode == PROC_MEMINFO_INODE) {
        struct kernel_memory_statistics memory;
        uintptr_t irq = arch_interrupt_save();
        kernel_memory_snapshot(heap->page_allocator, &memory);
        arch_interrupt_restore(irq);
        const char *names[] = {"MemTotal:       ", "MemFree:        ",
            "MemAvailable:   ", "Buffers:        ", "Cached:         ",
            "Shmem:          ", "Dirty:          ", "Writeback:      ",
            "SReclaimable:   ", "SwapTotal:      ", "SwapFree:       ", "SwapCached:     "};
        uint64_t bytes[] = {memory.total, memory.free, memory.available,
            memory.buffers, memory.cached, memory.shared, memory.dirty,
            memory.writeback, 0, 0, 0, 0};
        if(kernel_swap_active()) {
            kernel_swap_totals(&bytes[9],&bytes[10]);
            bytes[11]=kernel_swap_cached_bytes();
        }
        for (unsigned i = 0; i < sizeof(bytes) / sizeof(bytes[0]); i++)
            used += append_kib(data + used, names[i], bytes[i]);
        used+=append_kib(data+used,"AnonHugePages:  ",
            physical_page_thp_pages(heap->page_allocator)*BOAROS_PAGE_SIZE);
        struct kernel_hstate_snapshot huge;
        int error=kernel_hstate_default_snapshot(heap->page_allocator,&huge);
        if (error) { kernel_heap_release(heap,data); return error; }
        const char *huge_names[]={"HugePages_Total: ","HugePages_Free:  ","HugePages_Rsvd:  ","HugePages_Surp:  "};
        const uint64_t counts[]={huge.total,huge.free,huge.reserved,huge.surplus};
        for (unsigned i=0;i<4;i++) {
            size_t n=strlen(huge_names[i]); memcpy(data+used,huge_names[i],n); used+=n;
            used+=decimal(data+used,counts[i]); data[used++]='\n';
        }
        used+=append_kib(data+used,"Hugepagesize:    ",ARCH_MMU_HUGE_SIZE);
    } else if (node->inode == PROC_PID_MAX_INODE || node->inode == PROC_THREADS_MAX_INODE) {
        /* Each live thread needs one nonzero ID in the initial registry.
         * pid_max is exclusive. IDs retained by other roles reduce availability. */
        used = decimal(data, kernel_proc_pid_max() - (node->inode == PROC_THREADS_MAX_INODE));
        data[used++] = '\n';
    } else {
        uint64_t uptime = kernel_time_monotonic_ns() / 10000000U;
        uint64_t idle_ticks = kernel_scheduler_idle_ticks();
        uint64_t idle = (idle_ticks / KERNEL_TICKS_PER_SECOND) * 100U +
                        (idle_ticks % KERNEL_TICKS_PER_SECOND) * 100U /
                            KERNEL_TICKS_PER_SECOND;
        used = append_hundredths(data, uptime);
        data[used++] = ' ';
        used += append_hundredths(data + used, idle);
        data[used++] = '\n';
    }
    data[used] = '\0';
    *buffer = data;
    *length = used;
    return 0;
}

static void proc_accessed(struct kernel_vfs_file *file) { (void)file; }

static int proc_unmount(struct kernel_vfs_mount *mount)
{
    struct procfs_mount *proc = ((struct kernel_vfs_instance *)mount->private_data)->backend_data;
    struct kernel_vfs_instance *instance = &proc->instance;
    if (mount->covered_path || mount->root_path || mount->child_mounts ||
        instance->external_files || !kernel_vfs_nodes_idle(instance, NULL) || instance->paths)
        return -KERNEL_EBUSY;
    struct kernel_heap *heap = proc->heap;
    kernel_proc_view_release(proc->pid_view);
    kernel_heap_release(heap, proc);
    return 0;
}

static void initialize_backend(volatile struct kernel_vfs_backend *ops)
{
    /* Early VFS module tests execute at physical addresses before Sv39. */
    ops->type="proc";
    ops->namespace_execution = KERNEL_VFS_EXECUTION_CALLER;
    ops->error = proc_error;
    ops->root = proc_root;
    ops->lookup = proc_lookup;
    ops->readlink = proc_readlink;
    ops->readlink_inode = proc_readlink_inode;
    ops->lookup_readlink = proc_lookup_readlink;
    ops->follow_link = proc_follow_link;
    ops->reopen_link = proc_reopen_link;
    ops->stat_link = proc_stat_link;
    ops->close_node = proc_close_node;
    ops->open = proc_open;
    ops->stat = proc_stat;
    ops->permission=proc_permission;
    ops->statfs = proc_statfs;
    ops->dir_entry = proc_dir_entry;
    ops->snapshot = proc_snapshot;
    ops->control = proc_control;
    ops->accessed = proc_accessed;
    ops->unmount = proc_unmount;
}

int kernel_procfs_create_in(struct kernel_heap *heap, uint64_t flags,
    struct kernel_pid_registry *view,const char *options,struct kernel_vfs_mount **owner)
{
    if (!heap || !owner || *owner) return -KERNEL_EINVAL;
    uint64_t policy=KERNEL_PROC_MOUNT_DEFAULT;
    int error=kernel_procfs_parse_options(&policy,options);
    if (error) return error;
    struct procfs_mount *proc = 0;
    enum kernel_heap_status status = kernel_heap_allocate_zeroed(
        heap, 1U, sizeof(*proc), (void **)&proc);
    if (status != KERNEL_HEAP_STATUS_OK)
        return status == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    proc->heap = heap;
    proc->flags = flags;
    proc->policy = policy;
    if (view) { kernel_proc_view_retain(view); proc->pid_view = view; }
    else proc->pid_view = kernel_proc_view_acquire();
    initialize_backend(&proc->backend);
    proc->instance.ops = &proc->backend;
    proc->instance.heap = heap;
    proc->instance.backend_data = proc;
    proc->instance.read_only = (flags & 1U) != 0U;
    kernel_rwlock_init(&proc->instance.reconfiguration, 19, (uintptr_t)&proc->instance);
    kernel_mutex_init(&proc->instance.namespace_lock, 20U,
                      (uintptr_t)&proc->instance);
    kernel_raw_lock_init(&proc->instance.error_lock, KERNEL_RAW_RANK_OBJECT);
    proc->mount.id = kernel_vfs_allocate_mount_id();
    proc->mount.nosuid=!!(flags&2U);
    proc->mount.private_data = &proc->instance;
    proc->mount.state = VFS_MOUNT_STATE_LIVE;
    kernel_vfs_mount_initialize(&proc->mount);
    *owner = &proc->mount;
    return 0;
}

int kernel_procfs_create(struct kernel_heap *heap, uint64_t flags,
    struct kernel_vfs_mount **owner)
{ return kernel_procfs_create_in(heap, flags, NULL, NULL, owner); }

int kernel_procfs_is_mount(const struct kernel_vfs_mount *mount)
{
    const struct kernel_vfs_instance *instance = mount ? mount->private_data : NULL;
    return instance && instance->ops && instance->ops->root == proc_root;
}

int kernel_procfs_ipc_file(const struct kernel_vfs_file *file)
{
    if(!file || !kernel_procfs_is_mount(file->mount))return 0;
    const struct kernel_vfs_node *node=file->private_data;
    return node && (node->inode==PROC_SYSVIPC_SHM_INODE ||
        node->inode==PROC_SYSVIPC_SEM_INODE || node->inode==PROC_SYSVIPC_MSG_INODE);
}

int kernel_procfs_ipc_limits_open(const struct kernel_vfs_file *file, struct kernel_ipc_limits **owner)
{
    if (!file || !kernel_procfs_is_mount(file->mount)) return 0;
    const struct kernel_vfs_node *node = file->private_data;
    return node && proc_is_ipc_limit(node->inode) ?
        kernel_ipc_limits_open(kernel_task_ipc_namespace(), owner) : 0;
}

int kernel_procfs_user_map_open(const struct kernel_vfs_file *file,struct kernel_namespace **owner)
{
    if (!file || !kernel_procfs_is_mount(file->mount)) return 0;
    const struct kernel_vfs_node *node=file->private_data;
    if (node && proc_fan_local(node->inode)) {
        struct kernel_namespace *ns=kernel_credentials_current()->user_namespace;
        *owner=kernel_namespace_get(ns ? ns : kernel_userns_initial());
        return 0;
    }
    if (!node || !proc_user_map_kind(proc_inode_kind(node->inode))) return 0;
    return kernel_proc_userns_pin(proc_inode_pid(node->inode),proc_resource_identity(node->inode),owner);
}

int kernel_procfs_kpageflags_file(const struct kernel_vfs_file *file)
{
    if (!file || !kernel_procfs_is_mount(file->mount)) return 0;
    const struct kernel_vfs_node *node=file->private_data;
    return node && node->inode==PROC_KPAGEFLAGS_INODE;
}

int kernel_procfs_pagemap_open(const struct kernel_vfs_file *file,
    struct kernel_heap *heap, struct kernel_mm_pagemap **owner)
{
    const struct kernel_vfs_node *node = file->private_data;
    if (!node || !kernel_procfs_is_mount(file->mount) ||
        proc_inode_kind(node->inode) != PROC_PID_PAGEMAP_KIND) return 0;
    struct kernel_mm_pagemap *view;
    if (kernel_heap_allocate(heap, sizeof(*view), (void **)&view)) return -KERNEL_ENOMEM;
    int error = kernel_proc_pagemap_open(proc_inode_pid(node->inode),
        proc_resource_identity(node->inode), view);
    if (error) kernel_heap_release(heap, view);
    else *owner = view;
    return error;
}

struct kernel_pid *kernel_procfs_process_identity(const struct kernel_vfs_file *file)
{
    if(!file || !kernel_procfs_is_mount(file->mount))return 0;
    const struct kernel_vfs_node *node=file->private_data;
    return node && node->inode>=(UINT64_C(1)<<30U) &&
        proc_inode_kind(node->inode)==PROC_PID_DIR_KIND?node->backend_data:0;
}

int kernel_procfs_unmount_children(struct kernel_vfs_mount *root)
{
    if (!root || !root->private_data) return -KERNEL_EINVAL;
    while (root->first_child) {
        struct kernel_vfs_mount *leaf = root->first_child;
        while (leaf->first_child) leaf = leaf->first_child;

        int result = kernel_vfs_mount_prepare_detach(leaf, 0);
        if (result) return result;
        result = kernel_vfs_mount_detach(leaf, 0);
        if (result) return result;
        result = kernel_vfs_unmount(leaf);
        if (result) { kernel_vfs_disk_defer_cleanup(leaf); return result; }
    }
    return 0;
}
