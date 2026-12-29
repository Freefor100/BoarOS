#ifndef BOAROS_KERNEL_NAMESPACE_H
#define BOAROS_KERNEL_NAMESPACE_H

#include <stdint.h>
#include <stddef.h>

#define KERNEL_NS_MNT UINT32_C(0x00020000)
#define KERNEL_NS_UTS UINT32_C(0x04000000)
#define KERNEL_NS_PID UINT32_C(0x20000000)
#define KERNEL_NS_INITIAL_PID_ID UINT64_C(4026531836)
#define KERNEL_NS_IPC UINT32_C(0x08000000)
#define KERNEL_NS_INITIAL_UTS_ID UINT64_C(4026531838)
#define KERNEL_NS_INITIAL_IPC_ID UINT64_C(4026531839)
#define KERNEL_NS_NET UINT32_C(0x40000000)
#define KERNEL_NS_USER UINT32_C(0x10000000)
#define KERNEL_NS_CGROUP UINT32_C(0x02000000)
#define KERNEL_NS_INITIAL_NET_ID UINT64_C(0xeffffff9)
#define KERNEL_NS_ALL (KERNEL_NS_MNT|KERNEL_NS_UTS|KERNEL_NS_IPC|KERNEL_NS_PID|KERNEL_NS_NET|KERNEL_NS_USER|KERNEL_NS_CGROUP)

enum kernel_namespace_slot {
    KERNEL_NS_SLOT_MNT, KERNEL_NS_SLOT_UTS, KERNEL_NS_SLOT_IPC, KERNEL_NS_SLOT_PID,
    KERNEL_NS_SLOT_NET, KERNEL_NS_SLOT_USER, KERNEL_NS_SLOT_CGROUP, KERNEL_NS_SLOT_COUNT
};

static inline enum kernel_namespace_slot kernel_namespace_slot(uint32_t type)
{
    switch(type) {
    case KERNEL_NS_MNT: return KERNEL_NS_SLOT_MNT;
    case KERNEL_NS_UTS: return KERNEL_NS_SLOT_UTS;
    case KERNEL_NS_IPC: return KERNEL_NS_SLOT_IPC;
    case KERNEL_NS_PID: return KERNEL_NS_SLOT_PID;
    case KERNEL_NS_NET: return KERNEL_NS_SLOT_NET;
    case KERNEL_NS_USER: return KERNEL_NS_SLOT_USER;
    case KERNEL_NS_CGROUP: return KERNEL_NS_SLOT_CGROUP;
    default: return KERNEL_NS_SLOT_COUNT;
    }
}

struct kernel_heap;
struct kernel_open_file_description;
struct kernel_vfs_path;
struct kernel_credentials;

/* A task, an operation snapshot or a namespace FD holds one real reference.
 * Backends embed this first; the final owner calls destroy outside raw locks. */
struct kernel_namespace {
    uint32_t references;
    uint32_t type;
    uint64_t id;
    struct kernel_heap *heap;
    void (*destroy)(struct kernel_namespace *);
    struct kernel_namespace *user_owner;
};

uint64_t kernel_namespace_allocate_id(void);
void kernel_namespace_init(struct kernel_namespace *,uint32_t,
    struct kernel_heap *,void (*destroy)(struct kernel_namespace *));
struct kernel_namespace *kernel_namespace_get(struct kernel_namespace *);
void kernel_namespace_put(struct kernel_namespace *);
int kernel_namespace_open(struct kernel_namespace *,struct kernel_heap *,uint32_t,
    struct kernel_open_file_description **);
/* Snapshot owner pins the registry and its immutable ancestor chain. */
int kernel_pidns_parent(struct kernel_namespace *, struct kernel_namespace **);
int kernel_pidns_translate(struct kernel_namespace *, int32_t tid, int from_fd, int tgid);
/* Borrowed under an existing OFD owner. */
struct kernel_namespace *kernel_namespace_file(const struct kernel_open_file_description *);
int kernel_namespace_bind_mount(struct kernel_namespace *,struct kernel_heap *,
    struct kernel_vfs_path *);

enum kernel_userns_control { KERNEL_USERNS_UID_MAP, KERNEL_USERNS_GID_MAP, KERNEL_USERNS_SETGROUPS };
#define KERNEL_USERNS_MAX_DEPTH 32U
struct kernel_fan_limits { unsigned groups, marks; };
struct kernel_fan_limits *kernel_userns_fan_limits(struct kernel_namespace *);
struct kernel_userns_file { struct kernel_namespace *ns; const struct kernel_credentials *opener; };
struct kernel_namespace *kernel_userns_initial(void);
int kernel_userns_create(struct kernel_credentials *);
void kernel_userns_enter(struct kernel_credentials *, struct kernel_namespace *);
int kernel_userns_capable(const struct kernel_credentials *, const struct kernel_namespace *, unsigned);
int kernel_userns_can_see(const struct kernel_namespace *, const struct kernel_namespace *);
uint32_t kernel_userns_owner_uid(const struct kernel_namespace *);
uint32_t kernel_userns_id_down(const struct kernel_namespace *, int, uint32_t, uint32_t);
uint32_t kernel_userns_id_up(const struct kernel_namespace *, int, uint32_t);
int kernel_userns_allows_setgroups(const struct kernel_namespace *);
int kernel_userns_control(struct kernel_namespace *, enum kernel_userns_control, int,
    const struct kernel_credentials *, uint64_t *, char *, size_t, size_t *);

#endif
