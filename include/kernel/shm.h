#ifndef BOAROS_KERNEL_SHM_H
#define BOAROS_KERNEL_SHM_H

#include <stdint.h>
#include <stddef.h>

#include <kernel/avl.h>
#include <kernel/ipc.h>

#define KERNEL_SHM_HUGETLB 04000
#define KERNEL_SHM_NORESERVE 010000
#define KERNEL_SHM_HUGE_SHIFT 26U
#define KERNEL_SHM_HUGE_MASK 63U

#define KERNEL_SHM_RDONLY 010000
#define KERNEL_SHM_RND    020000
#define KERNEL_SHM_REMAP  040000
#define KERNEL_SHM_EXEC   0100000

#define KERNEL_SHM_LOCKED 02000

#define KERNEL_SHM_LOCK   11
#define KERNEL_SHM_UNLOCK 12
#define KERNEL_SHM_STAT   13
#define KERNEL_SHM_INFO   14
#define KERNEL_SHM_STAT_ANY 15

#define KERNEL_SHMMIN 1ULL
#define KERNEL_SHMMNI 128U
#define KERNEL_SHMMNI_MAX 32768U
#define KERNEL_SHMMAX (1024ULL * 1024ULL * 1024ULL) /* 1 GiB */
#define KERNEL_SHMALL (KERNEL_SHMMAX >> 12)

struct kernel_shmid64_ds {
    struct kernel_ipc64_perm shm_perm;
    uint64_t shm_segsz;
    int64_t shm_atime;
    int64_t shm_dtime;
    int64_t shm_ctime;
    int32_t shm_cpid;
    int32_t shm_lpid;
    uint64_t shm_nattch;
    uint64_t __unused4;
    uint64_t __unused5;
};

struct kernel_shminfo64 {
    uint64_t shmmax;
    uint64_t shmmin;
    uint64_t shmmni;
    uint64_t shmseg;
    uint64_t shmall;
    uint64_t __unused1;
    uint64_t __unused2;
    uint64_t __unused3;
    uint64_t __unused4;
};

struct kernel_shm_info {
    int32_t used_ids;
    uint32_t __pad;
    uint64_t shm_tot;
    uint64_t shm_rss;
    uint64_t shm_swp;
    uint64_t swap_attempts;
    uint64_t swap_successes;
};

_Static_assert(sizeof(struct kernel_shmid64_ds) == 112, "shmid64_ds layout");
_Static_assert(sizeof(struct kernel_shminfo64) == 72, "shminfo64 layout");
_Static_assert(sizeof(struct kernel_shm_info) == 48 &&
    offsetof(struct kernel_shm_info, shm_tot) == 8, "shm_info layout");

struct kernel_namespace;
struct kernel_shm_table;
struct kernel_memory_object;
struct kernel_hugetlb_map;
struct kernel_uid_account;

struct kernel_shm_segment {
    struct kernel_namespace *namespace;
    struct kernel_shm_table *table;
    struct kernel_avl_node key_index;
    int32_t shmid;
    uint16_t seq;
    int32_t key;
    uint64_t size;
    uint64_t aligned_size;
    struct kernel_memory_object *memory;
    struct kernel_hugetlb_map *hugetlb;
    struct kernel_uid_account *lock_account;
    uint64_t nattch;
    uint32_t attachments;
    int64_t atime;
    int64_t dtime;
    int64_t ctime;
    struct kernel_pid *cpid;
    struct kernel_pid *lpid;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t cuid;
    uint32_t cgid;
    uint8_t marked_for_deletion;
    uint8_t active;
};

/* Stable logical attachment shared by its VMA fragments and fork copies.
 * Temporary owners do not contribute to the user-visible fragment count. */
struct kernel_shm_attachment {
    struct kernel_heap *heap;
    struct kernel_namespace *namespace;
    struct kernel_shm_segment *segment;
    struct kernel_memory_object *memory;
    struct kernel_hugetlb_map *hugetlb;
    uint64_t start, end;
    uint64_t file_identity;
    int32_t shmid;
    uint32_t references;
};

struct kernel_heap;
struct physical_page_allocator;
struct kernel_task;
struct kernel_mm;

enum kernel_shm_status {
    KERNEL_SHM_STATUS_OK = 0,
    KERNEL_SHM_STATUS_INVALID_ARGUMENT,
    KERNEL_SHM_STATUS_NO_MEMORY,
    KERNEL_SHM_STATUS_NO_SPACE,
    KERNEL_SHM_STATUS_NOT_FOUND,
    KERNEL_SHM_STATUS_EXIST,
    KERNEL_SHM_STATUS_REMOVED,
    KERNEL_SHM_STATUS_STATE,
};

enum kernel_shm_status kernel_shm_init(
    struct kernel_heap *heap, struct physical_page_allocator *allocator);

int kernel_shm_get(struct kernel_task *caller, int32_t key, uint64_t size,
                   int32_t shmflg, int32_t *out_shmid);

int kernel_shm_at(struct kernel_task *caller, int32_t shmid, uint64_t shmaddr,
                  int32_t shmflg, uint64_t *out_attached_addr);
int kernel_shm_at_mm(struct kernel_mm *mm, struct kernel_task *caller, int32_t shmid, uint64_t shmaddr,
                     int32_t shmflg, uint64_t *out_attached_addr);

int kernel_shm_dt(struct kernel_task *caller, uint64_t shmaddr);
int kernel_shm_dt_mm(struct kernel_mm *mm, uint64_t shmaddr);

int kernel_shm_ctl(struct kernel_task *caller, int32_t shmid, int32_t cmd,
                   uint64_t user_buf, int64_t *out_result);
int kernel_shm_ctl_mm(struct kernel_mm *mm, int32_t shmid, int32_t cmd,
                      uint64_t user_buf, int64_t *out_result);

enum kernel_shm_status kernel_shm_attachment_create(
    struct kernel_shm_segment *segment, uint64_t start, uint64_t end,
    const struct kernel_shm_attachment *source,
    struct kernel_shm_attachment **owner);
void kernel_shm_attachment_acquire(struct kernel_shm_attachment *attachment);
/* Consumes the owner; accepts an empty slot for scoped cleanup. */
void kernel_shm_attachment_release(struct kernel_shm_attachment **owner);
/* Only committed VMA descriptors contribute to nattch. These cannot sleep. */
void kernel_shm_attachment_open(struct kernel_shm_attachment *attachment);
void kernel_shm_attachment_close_for_task(struct kernel_shm_attachment *,const struct kernel_task *);
void kernel_shm_attachment_close(struct kernel_shm_attachment *attachment);

/* CPU0 namespace caller, as with shmget/shmctl. Includes attached RMID segments;
 * rss and swap report bytes, copied while the segment's memory owner is stable. */
struct kernel_pid_registry;
int kernel_shm_proc_next(struct kernel_namespace *,struct kernel_pid_registry *,uint32_t *cursor, int32_t *id,
                         struct kernel_shmid64_ds *row, uint64_t *rss, uint64_t *swap);

#endif /* BOAROS_KERNEL_SHM_H */
