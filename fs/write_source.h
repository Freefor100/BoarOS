#ifndef BOAROS_FS_WRITE_SOURCE_H
#define BOAROS_FS_WRITE_SOURCE_H

#include "uaccess_iov_internal.h"
#include "../mm/uaccess_internal.h"
#include <kernel/cost.h>
#include <kernel/irq.h>
#include <kernel/cpu.h>
#include <kernel/page_cache.h>
#include <kernel/task.h>
#include <string.h>

struct kernel_page_cache;
struct kernel_vfs_file;

#if BOAROS_MAX_CPUS == 1 && ARCH_UACCESS_NATIVE
/* Resolve both user pages before changing either side. A failed probe
 * leaves the complete span for the ordinary fault and pin path. The caller
 * holds the inode lock and one file page throughout this bounded copy. */
static inline bool memory_file_copy_ready(struct kernel_mm *mm, uint64_t user,
    unsigned char *file, uint64_t physical, size_t length, unsigned access)
{
#if defined(BOAROS_ARCH_AARCH64)
    /* A kernel alias cannot enforce the user's logical allocation tag. */
    if (aarch64_mte_storage_active() || user >> 56) return false;
#endif
    if (kernel_user_range_check(user,length)) return false;
    size_t first = BOAROS_PAGE_SIZE - (user & BOAROS_PAGE_MASK);
    if (first > length) first = length;
    void *a, *b = NULL;
    kernel_preempt_disable();
    {
        KERNEL_IRQ_SCOPE(irq);
        a = kernel_mm_ready_cache_address(mm,user,access,physical);
        if (a && first < length)
            b = kernel_mm_ready_cache_address(mm,user+first,access,physical);
    }
    bool ready = a && (first == length || b);
    if (ready && access == KERNEL_MM_WRITE) {
        memmove(a,file,first);
        if (b) memmove(b,file+first,length-first);
    } else if (ready) {
        memmove(file,a,first);
        if (b) memmove(file+first,b,length-first);
    }
    kernel_preempt_enable();
    return ready;
}
#endif

/* 两种实际写入来源共用最终页填入；data仅在当前片段pin存活时借用用户RAM。 */
/* Only the no-fault pin path may sample input before write admission. */
#if BOAROS_USER_SMP && !defined(BOAROS_ARCH_AARCH64)
#define CACHE_WRITE_PREFILL 1
struct kernel_cache_write_batch {
    struct kernel_page_cache *cache;
    void *entries[KERNEL_MM_USER_READ_BATCH];
    unsigned count;
};
#else
#define CACHE_WRITE_PREFILL 0
#endif

struct kernel_vfs_write_source {
#if CACHE_WRITE_PREFILL
    struct kernel_cache_write_batch *prefill;
#endif
    const unsigned char *data;
    struct kernel_mm *mm;
    struct kernel_uaccess_iov_cursor user;
    enum kernel_uaccess_status access;
    size_t chunks;
    int direct, user_payload, staging_error;
    bool overwrite_mapped, worker_copy;
    const struct kernel_lock_guard *operation;
    const struct kernel_page_cache_read_page *cached;
    size_t cached_offset;
    const struct kernel_mm_long_pin *pinned;
};

#if CACHE_WRITE_PREFILL
void kernel_page_cache_prefill(struct kernel_vfs_node *, uint64_t, size_t,
    struct kernel_vfs_write_source *, struct kernel_cache_write_batch *);
void kernel_page_cache_discard_prefill(struct kernel_cache_write_batch *);
static inline void release_prefill(struct kernel_cache_write_batch *batch)
{
    if (batch->cache) kernel_page_cache_discard_prefill(batch);
}
#endif

static inline size_t kernel_vfs_write_source_span(
    struct kernel_vfs_write_source *source, size_t limit)
{
    if (!source->mm) return limit;
    uint64_t address;
    return kernel_uaccess_iov_span(&source->user, limit, &address);
}

static inline void kernel_vfs_write_source_use_pin(
    struct kernel_vfs_write_source *source, const struct kernel_mm_user_pin *pin)
{
    uint64_t address=source->user.iov[source->user.index].base+source->user.offset;
    source->data=(const unsigned char *)pin->page+(address&BOAROS_PAGE_MASK);
}

static inline void kernel_vfs_write_source_copy(
    struct kernel_vfs_write_source *source, void *destination, size_t size)
{
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag = kernel_cost_capture();
    uint64_t start = source->mm ? kernel_cost_clock() : 0;
#endif
    /* MAP_SHARED来源可以就是目标页，按该实际片段的重叠方向复制。 */
    memmove(destination, source->data, size);
    if (source->mm) {
#if BOAROS_COST_DIAGNOSTICS
        kernel_cost_add_tag(tag, COST_UACCESS_COPY_TICKS, kernel_cost_clock() - start);
        kernel_cost_add_tag(tag, COST_UACCESS_COPY_BYTES, size);
#endif
        COST_ADD(COPY_FROM_USER, size); COST_IO_ADD(3, size);
    } else COST_ADD(CACHE_COPY, size);
}

static inline void kernel_vfs_write_source_advance(
    struct kernel_vfs_write_source *source, size_t size)
{
    if (source->mm) { source->user.offset += size; source->data = 0; source->chunks++; }
    else source->data += size;
}

/* 连续来源填一个目标页至多涉及两个用户页。散布来源也只保留这份
 * 有界前缀；pin固定在原地址，跨目标页或等待前归还，不保存载荷副本。 */
struct kernel_vfs_write_view {
    struct kernel_mm_user_pin pins[2];
    uint64_t pages[2];
    size_t size,first;
    unsigned count;
#if defined(__riscv) || defined(__loongarch__)
    struct kernel_task_io_buffer staging;
#endif
};

#if defined(__riscv) || defined(__loongarch__)
int kernel_vfs_write_source_prepare_secret(struct kernel_vfs_write_source *,uint64_t address,
    struct kernel_vfs_write_view *);
#endif

static inline int kernel_vfs_write_source_prepare(struct kernel_vfs_write_source *source,
    size_t limit,struct kernel_vfs_write_view *view)
{
    if (view->count) __builtin_trap();
    view->size=0;view->first=kernel_vfs_write_source_span(source,limit);
    if (!view->first) { source->access=KERNEL_UACCESS_STATUS_STATE;return 0; }
    if (!source->mm) { view->size=limit;return 1; }
    uint64_t address=source->user.iov[source->user.index].base+source->user.offset;
    view->pages[0]=address&~BOAROS_PAGE_MASK;
    view->size=view->first;
    struct kernel_uaccess_iov_cursor cursor=source->user;
    cursor.offset+=view->first;
    uint64_t next=0;
    size_t part=view->size<limit?kernel_uaccess_iov_span(&cursor,limit-view->size,&next):0;
    if (part && (next&~BOAROS_PAGE_MASK)!=view->pages[0]) {
        source->access=kernel_uaccess_pin_user_pair(source->mm,address,next,KERNEL_MM_READ,
            view->pins,&view->count);
        if (source->access) {
#if defined(__riscv) || defined(__loongarch__)
            if (source->access==KERNEL_UACCESS_STATUS_FAULT)
                return kernel_vfs_write_source_prepare_secret(source,address,view);
#endif
            return 0;
        }
        kernel_vfs_write_source_use_pin(source,&view->pins[0]);
        if (view->count==1) return 1;
        view->pages[1]=next&~BOAROS_PAGE_MASK;
        view->size+=part;cursor.offset+=part;
    } else {
        source->access=kernel_uaccess_pin_user_page(source->mm,address,KERNEL_MM_READ,&view->pins[0]);
        if (source->access) {
#if defined(__riscv) || defined(__loongarch__)
            if (source->access==KERNEL_UACCESS_STATUS_FAULT)
                return kernel_vfs_write_source_prepare_secret(source,address,view);
#endif
            return 0;
        }
        kernel_vfs_write_source_use_pin(source,&view->pins[0]);
        view->count=1;
    }
    while (view->size<limit) {
        size_t part=kernel_uaccess_iov_span(&cursor,limit-view->size,&address);
        if (!part) __builtin_trap();
        uint64_t page=address&~BOAROS_PAGE_MASK;
        unsigned index=0;
        while (index<view->count && view->pages[index]!=page) index++;
        if (index==view->count) {
            if (index==2) break;
            /* MM编辑者可能正排空首pin；后续页只取得现成许可，
             * 先提交已有前缀，下一轮无pin后再处理真正缺页。 */
            COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);
            enum kernel_mm_status status=kernel_mm_pin_user_page(source->mm,address,
                KERNEL_MM_READ,&view->pins[index]);
            if (status==KERNEL_MM_STATUS_NOT_MAPPED || status==KERNEL_MM_STATUS_ACCESS ||
                status==KERNEL_MM_STATUS_CONFLICT || status==KERNEL_MM_STATUS_ADDRESS_SPACE ||
                status==KERNEL_MM_STATUS_BUS_FAULT || status==KERNEL_MM_STATUS_NO_MEMORY) break;
            if (status) __builtin_trap();
            view->pages[index]=page;view->count++;
        }
        view->size+=part;cursor.offset+=part;
    }
    return 1;
}

void kernel_vfs_write_source_copy_cached(struct kernel_vfs_write_source *,void *destination,size_t);
static inline void kernel_vfs_write_source_copy_view(struct kernel_vfs_write_source *source,
    void *destination,const struct kernel_vfs_write_view *view)
{
    if (source->cached) {
        kernel_vfs_write_source_copy_cached(source,destination,view->size);
        return;
    }
    if (source->pinned) {
        unsigned char *output = destination;
        size_t remaining = view->size;
        while (remaining) {
            size_t n = BOAROS_PAGE_SIZE - source->cached_offset;
            if (n > remaining) n = remaining;
            memmove(output, (const unsigned char *)source->pinned->page + source->cached_offset, n);
            output += n;
            remaining -= n;
            source->cached_offset += n;
            if (source->cached_offset == BOAROS_PAGE_SIZE) {
                source->pinned++;
                source->cached_offset = 0;
            }
        }
        return;
    }
#if defined(__riscv) || defined(__loongarch__)
    if (view->staging.allocator) {
        memcpy(destination,source->data,view->size);
        COST_ADD(CACHE_COPY,view->size);
        kernel_vfs_write_source_advance(source,view->size);
        return;
    }
#endif
    kernel_vfs_write_source_copy(source,destination,view->first);
    kernel_vfs_write_source_advance(source,view->first);
    for (size_t copied=view->first;copied<view->size;) {
        size_t part=kernel_vfs_write_source_span(source,view->size-copied);
        if (!part) __builtin_trap();
        uint64_t address=source->user.iov[source->user.index].base+source->user.offset;
        unsigned index=0;
        while (index<view->count && view->pages[index]!=(address&~BOAROS_PAGE_MASK)) index++;
        if (index==view->count) __builtin_trap();
        kernel_vfs_write_source_use_pin(source,&view->pins[index]);
        kernel_vfs_write_source_copy(source,(unsigned char *)destination+copied,part);
        kernel_vfs_write_source_advance(source,part);copied+=part;
    }
}

static inline void kernel_vfs_write_source_finish(struct kernel_vfs_write_source *source,
    struct kernel_vfs_write_view *view)
{
    if (view->count==2) kernel_mm_unpin_user_pair(view->pins);
    else if (view->count) kernel_mm_unpin_user_page(view->pins);
#if defined(__riscv) || defined(__loongarch__)
    if (view->staging.allocator) kernel_task_io_buffer_release(&view->staging);
#endif
    view->count=0;
    if (source->mm) source->data=NULL;
}

/* An optional inode writer can cover space admission in the calling thread.
 * The cache releases it before allocating or borrowing user pages. */
int kernel_page_cache_write_source(struct kernel_page_cache *, struct kernel_vfs_file *,
    uint64_t offset, struct kernel_vfs_write_source *, size_t size, size_t *written,
    struct kernel_lock_guard *admission);
/* The inode I/O writer stabilizes the admitted mapping or reservation.
 * Returns accepted bytes (0 for fallback, full length, or partial prefix). */
size_t kernel_page_cache_try_write_resident(struct kernel_page_cache *, struct kernel_vfs_node *,
    uint64_t offset, struct kernel_vfs_write_source *, size_t length, bool *notify_dirty);
void kernel_page_cache_notify_dirty_node(struct kernel_page_cache *, struct kernel_vfs_node *);
#if BOAROS_MAX_CPUS == 1
/* Caller holds local interrupts masked and verified inode/cache locks idle. */
bool kernel_page_cache_try_write_resident_user_irqs_off(struct kernel_page_cache *,
    struct kernel_vfs_node *, uint64_t offset, struct kernel_mm *, uint64_t address,
    size_t length, bool *notify_dirty);
bool kernel_vfs_try_write_cached_user_irqs_off(struct kernel_vfs_file *, struct kernel_mm *,
    uint64_t user_buffer, size_t count, uint64_t *offset_in_out, uint64_t fsize_limit,
    bool *notify_dirty_out, struct kernel_page_cache **cache_out,
    struct kernel_vfs_node **node_out);
#else
enum kernel_cache_write_mode {
    CACHE_WRITE_LOCK, CACHE_WRITE_TRY, CACHE_WRITE_WORKER
};
size_t kernel_vfs_try_write_cached_user_smp(struct kernel_vfs_file *, struct kernel_mm *,
    uint64_t user_buffer, size_t count, uint64_t *offset_in_out, uint64_t fsize_limit,
    bool *notify_dirty_out, struct kernel_page_cache **cache_out,
    struct kernel_vfs_node **node_out, enum kernel_cache_write_mode mode);
#endif
/* The file-copy caller holds the destination write operation and the source
 * prefix alive until this returns. Source and destination are distinct inodes. */
int kernel_vfs_pwrite_cached(struct kernel_vfs_file *,uint64_t offset,
    const struct kernel_page_cache_read_page *,size_t source_offset,size_t size,size_t *written,
    const struct kernel_lock_guard *operation);

#endif
