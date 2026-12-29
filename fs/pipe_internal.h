#ifndef BOAROS_FS_PIPE_INTERNAL_H
#define BOAROS_FS_PIPE_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include <kernel/scheduler.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/sync.h>
#include <kernel/raw_lock.h>
#include <kernel/vfs.h>
#include "flock.h"

struct kernel_heap;
struct physical_page_allocator;
struct kernel_mm;
struct kernel_uaccess_iovec;
struct kernel_uid_account;

struct kernel_pipe_buffer {
    unsigned char *page;
    uint16_t offset, length;
    uint8_t can_merge, order; /* page is a base-page window; owner is its aligned compound head. */
    uint8_t reusable; /* Exclusively owned backing from the ordinary copy path. */
    uint8_t packet; /* End the read here even if the writer later clears O_DIRECT. */
};
#define KERNEL_PIPE_INLINE_SLOTS 16U
#define KERNEL_PIPE_NO_SLOT UINT32_MAX

/* Shared pipe endpoint and ring ownership. */
struct kernel_pipe {
    struct kernel_flock_identity flock_identity;
    struct kernel_heap *heap;
    uint64_t proc_identity;
    uint32_t mode;
    uint32_t uid, gid;
    struct kernel_vfs_timespec atime, mtime, ctime;
    struct physical_page_allocator *allocator;
    struct kernel_pipe_buffer *buffers;
    struct kernel_pipe_buffer inline_buffers[KERNEL_PIPE_INLINE_SLOTS];
    struct kernel_uid_account *account; /* 创建者真实UID；改权和传递OFD不转移额度。 */
    uint32_t head, tail, slots, ring_size;
    uint64_t bytes;
    struct kernel_vfs_node *fifo_node; /* 弱关联；每个owner另持节点引用。 */
    uint32_t owners;
    uint64_t reader_generation, writer_generation;
    uint32_t readers;
    uint32_t writers;
    struct kernel_wait_queue read_queue;
    struct kernel_wait_queue write_queue;
    struct kernel_wait_queue both_queue;
    struct kernel_wait_queue async_events;
    uint32_t read_slot, merge_slot;
    /* The reader reservation's raw guard also protects the ring state. */
    struct kernel_mutex read_lock, write_lock;
#if PHYSICAL_PAGE_PIPE_CACHES
    struct physical_page_pipe_cache spare;
#endif
};

static inline struct kernel_raw_lock *kernel_pipe_metadata_lock(struct kernel_pipe *pipe)
{
    return &pipe->read_lock.lock.metadata;
}

#define KERNEL_PIPE_ENDPOINT_READ 1U
#define KERNEL_PIPE_ENDPOINT_WRITE 2U
#define KERNEL_PIPE_ENDPOINT_BOTH 3U
#define KERNEL_PIPE_NONBLOCK UINT32_C(00004000)
#define KERNEL_PIPE_DEFAULT_CAPACITY ((uint64_t)KERNEL_PIPE_INLINE_SLOTS * BOAROS_PAGE_SIZE)
#define KERNEL_PIPE_ATOMIC_WRITE UINT64_C(4096)

/* 调用者持有端点/OFD引用；resize可等待已有用户复制资格。 */
uint32_t kernel_pipe_max_size(void);
int kernel_pipe_set_max_size(uint64_t size);
uint64_t kernel_pipe_user_limit(int hard);
void kernel_pipe_set_user_limit(int hard, uint64_t pages);
int64_t kernel_pipe_capacity(struct kernel_pipe *,int command,uint64_t argument);

enum kernel_pipe_status {
    KERNEL_PIPE_STATUS_OK = 0,
    KERNEL_PIPE_STATUS_INVALID_ARGUMENT,
    KERNEL_PIPE_STATUS_NO_MEMORY,
    KERNEL_PIPE_STATUS_STATE,
};
/* 读写资格分别固定片段；同页尾部合并另由metadata标记协调。核心不处理用户信号。
 * bytes保留已接纳前缀，broken独立报告断端，包括部分接纳后的断端。 */
struct kernel_pipe_result { int64_t bytes; unsigned broken; };

struct kernel_pipe;

enum kernel_pipe_status kernel_pipe_create(
    struct kernel_heap *heap,
    struct kernel_pipe **owner);
/* 私有发布检查全部端点与队列owner；commit前所有pipe必须先检查通过。
 * 已sealed的pipe只能经已校验域继续安装，不产生域外观察者。 */


int kernel_pipe_fifo_open(struct kernel_heap *heap, struct kernel_vfs_node *node,
    uint32_t flags, struct kernel_pipe **owner, uint8_t *endpoint,
    uint64_t *observed_writers);

uint64_t kernel_pipe_proc_identity(const struct kernel_pipe *pipe);
int kernel_pipe_stat(const struct kernel_pipe *pipe, struct kernel_vfs_stat *stat);
int kernel_pipe_set_mode(struct kernel_pipe *pipe, uint32_t mode);
int kernel_pipe_set_owner(struct kernel_pipe *pipe, uint32_t uid, uint32_t gid);

/* Disposes a newly-created pipe before either endpoint is attached. */
enum kernel_pipe_status kernel_pipe_destroy_unowned(
    struct kernel_pipe *pipe);

int kernel_pipe_check_task_domain(struct kernel_pipe *);
enum kernel_pipe_status kernel_pipe_acquire_endpoint(
    struct kernel_pipe *pipe,
    uint32_t endpoint);

/* 最后端点归还全部已分配槽页，包括未发布的写入页。 */
enum kernel_pipe_status kernel_pipe_release_endpoint(
    struct kernel_pipe *pipe,
    uint32_t endpoint);

/* The file layer admits the endpoint and user range for readv/writev.
 * Copying still checks user pages. */
/* Copy qualification keeps a fixed published byte prefix and its pages alive. */
struct kernel_pipe_read_borrow {
    struct kernel_pipe *pipe;
    struct kernel_lock_guard guard;
    size_t length;
    const unsigned char *first_data;
    size_t first_length;
    uint64_t cursor_position;
    uint32_t cursor_slot;
    uint16_t packet_length;
};
int64_t kernel_pipe_read_begin(struct kernel_pipe *,size_t count,int nonblocking,
    struct kernel_pipe_read_borrow *);
void kernel_pipe_read_finish(struct kernel_pipe_read_borrow *,size_t consumed);
void kernel_pipe_read_copy(struct kernel_pipe_read_borrow *,size_t offset,void *target,size_t count);
void kernel_pipe_read_fragment(struct kernel_pipe_read_borrow *,size_t offset,const void **data,size_t *count);
/* The writer owns this guard until finish. A successful push transfers one
 * physical-page reference; shared pages never accept subsequent tail merging. */
struct kernel_pipe_write_borrow { struct kernel_pipe *pipe; struct kernel_lock_guard guard; uint32_t slots; unsigned changed; };
int kernel_pipe_write_begin(struct kernel_pipe *,int nonblocking,struct kernel_pipe_write_borrow *);
int kernel_pipe_push_page(struct kernel_pipe_write_borrow *,void *page,size_t offset,size_t length);
/* Publish one bounded cache run. Success transfers all page references. */
int kernel_pipe_push_pages(struct kernel_pipe_write_borrow *,void *const *,size_t offset,size_t length);
void kernel_pipe_write_finish(struct kernel_pipe_write_borrow *);
int64_t kernel_pipe_link(struct kernel_pipe *,struct kernel_pipe *,size_t count,
    int nonblocking,int consume,unsigned *broken);
int64_t kernel_pipe_vmsplice(struct kernel_pipe *,struct kernel_mm *,
    const struct kernel_uaccess_iovec *,size_t count,uint64_t bytes,int nonblocking,unsigned *broken);
/* vmsplice to userspace consumes only the delivered byte count, across packets. */
int64_t kernel_pipe_vmsplice_read(struct kernel_pipe *,struct kernel_mm *,
    const struct kernel_uaccess_iovec *,size_t count,uint64_t bytes,int nonblocking);

enum kernel_pipe_status kernel_pipe_readv(
    struct kernel_pipe *pipe,
    struct kernel_mm *mm,
    const struct kernel_uaccess_iovec *iov,
    size_t iov_count,
    uint64_t count,
    uint32_t open_flags,
    int64_t *linux_result);

enum kernel_pipe_status kernel_pipe_writev(
    struct kernel_pipe *pipe,
    struct kernel_mm *mm,
    const struct kernel_uaccess_iovec *iov,
    size_t iov_count,
    uint64_t count,
    uint32_t open_flags,
    struct kernel_pipe_result *result);

uint32_t kernel_pipe_poll(
    struct kernel_pipe *pipe,
    uint32_t endpoint,
    uint64_t observed_writers,
    struct kernel_wait_queue **out_queue);

enum kernel_pipe_status kernel_pipe_write_buffer(
    struct kernel_pipe *pipe, const void *buffer, size_t count,
    uint32_t open_flags, struct kernel_pipe_result *result);

#endif
