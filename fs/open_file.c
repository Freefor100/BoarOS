#include <kernel/credentials.h>
#include <kernel/async_io.h>
#include <kernel/tmpfs.h>
#include <kernel/pidfd.h>
#include "open_file_internal.h"
#include "lease.h"
#include "fanotify_internal.h"
#include <kernel/namespace.h>
#include <kernel/procfs.h>
#include <kernel/proc_task.h>
#include <kernel/ipc_namespace.h>
#include <kernel/io_uring.h>
#include "block_file_internal.h"
#include "record_lock.h"
#include "pipe_internal.h"
#include "vfs_internal.h"
#include "vfs_objects.h"
#include "cgroup_internal.h"
#include "char_device_internal.h"
#include "files/epoll_internal.h"
#include "files/private.h"

#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_cgroup_namespace_current
#endif

#include <arch/context.h>
#include <arch/platform_io.h>
#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/event_fd.h>
#include "vfs_notify.h"
#include <kernel/mqueue.h>
#include <kernel/signal_fd.h>
#include <kernel/heap.h>
#include <kernel/open_file.h>
#include <kernel/bpf.h>
#include <kernel/socket_control.h>
#include <kernel/task.h>
#include <kernel/page_cache.h>
#include <kernel/file_mapping.h>
#include <kernel/files.h>
#include <kernel/memory_object.h>
#include <kernel/tmpfs.h>
#include <kernel/socket.h>
#include <kernel/vfs.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static int open_file_live(
    const struct kernel_open_file_description *file);

struct fallocate_call {
    const struct kernel_credentials *credentials;
    struct kernel_vfs_file *file;
    const struct kernel_lock_guard *operation;
    struct kernel_vfs_size_limit *size_limit;
    uint64_t offset, length;
    unsigned mode;
    int result;
};
static void fallocate_cpu0(void *argument)
{
    struct fallocate_call *call=argument;
    const struct kernel_credentials *previous=kernel_credentials_override(call->credentials);
    call->result=kernel_vfs_fallocate_borrowing(call->file,call->mode,
        call->offset,call->length,call->operation,call->size_limit);
    (void)kernel_credentials_override(previous);
}

int kernel_open_file_fallocate(struct kernel_open_file_description *file,
    unsigned mode,int64_t offset,int64_t length,struct kernel_vfs_size_limit *limit)
{
    if (!open_file_live(file)) return -KERNEL_EBADF;
    if (offset<0 || length<=0) return -KERNEL_EINVAL;
    if (!kernel_vfs_fallocate_mode_supported(mode)) return -KERNEL_EOPNOTSUPP;
    if (file->kind==KERNEL_OPEN_FILE_KIND_PATH || !(file->open_flags&3U)) return -KERNEL_EBADF;
    if (file->kind==KERNEL_OPEN_FILE_KIND_PIPE) return -KERNEL_ESPIPE;
    if (file->kind==KERNEL_OPEN_FILE_KIND_DIRECTORY) return -KERNEL_EISDIR;
    if (file->kind==KERNEL_OPEN_FILE_KIND_BLOCK) {
        if (length>INT64_MAX-offset) return -KERNEL_EFBIG;
        return kernel_block_file_fallocate(file,mode,offset,length);
    }
    if (file->kind!=KERNEL_OPEN_FILE_KIND_REGULAR) return -KERNEL_ENODEV;
    if (length>INT64_MAX-offset) return -KERNEL_EFBIG;
    int result;
    if (kernel_vfs_file_metadata_requires_cpu0(&file->file)) {
        struct kernel_io_context *io=kernel_io_context_current();
        if (io->locks || io->user_pins || io->cache_writes || kernel_cpu_current()->raw_locks ||
            !kernel_scheduler_can_sleep() || arch_external_interrupt_active()) __builtin_trap();
        KERNEL_LOCK_SCOPE(operation);
        kernel_vfs_file_write_lock(&file->file,&operation);
        struct fallocate_call call={.credentials=kernel_credentials_current(),.file=&file->file,
            .operation=&operation,.offset=(uint64_t)offset,.length=(uint64_t)length,
            .mode=mode,.result=-KERNEL_EIO,.size_limit=limit};
        if (kernel_page_cache_run_cpu0_borrowing(kernel_open_file_page_cache(file),
            fallocate_cpu0,&call,&operation)) __builtin_trap();
        result=call.result;
    } else result=kernel_vfs_fallocate_borrowing(&file->file,mode,(uint64_t)offset,
        (uint64_t)length,NULL,limit);
    /* 同步写的持久目标在归还写操作资格后等待，MM来源借用仍保活OFD。 */
    if (!result && (file->open_flags&KERNEL_FILES_O_DSYNC))
        result=kernel_vfs_sync(&file->file,0,&file->observed_writeback_error);
    return result;
}

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
enum kernel_page_cache_fault_window kernel_open_file_read_narrow_window(
    const struct kernel_open_file_description *file, uint64_t offset, uint64_t length, bool positioned)
{
    if (length<=512U || length>BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK))
        return KERNEL_PAGE_CACHE_FAULT_SINGLE;
    unsigned state=__atomic_load_n(&file->read_sequential,__ATOMIC_RELAXED);
    if (!(state&READ_TRACKED) || (state&(READ_FORWARD_SEEK|READ_WIDE)) ||
        __atomic_load_n(&file->read_end,__ATOMIC_RELAXED)!=offset ||
        !kernel_open_file_speculative_read_allowed(file))
        return KERNEL_PAGE_CACHE_FAULT_SINGLE;
#if BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP
    if (state&READ_POSITIONED_DEMAND)
        return positioned ? KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND : KERNEL_PAGE_CACHE_FAULT_SINGLE;
#else
    (void)positioned;
#endif
    if (state&READ_NARROW_STREAM) return KERNEL_PAGE_CACHE_READ_STREAM_AHEAD;
#if defined(__loongarch__)
    return KERNEL_PAGE_CACHE_READ_QUEUED_AHEAD;
#else
    return length==BOAROS_PAGE_SIZE ? KERNEL_PAGE_CACHE_READ_QUEUED_AHEAD :
        KERNEL_PAGE_CACHE_FAULT_SINGLE;
#endif
}

bool kernel_open_file_positioned_read_ahead(struct kernel_open_file_description *file,
    uint64_t offset,uint64_t length)
{
    bool small = length <= 512 && length <= BOAROS_PAGE_SIZE - (offset & BOAROS_PAGE_MASK);
    if ((!small && (length < 16384 ||
        !__atomic_load_n(&file->positioned_read_header,__ATOMIC_RELAXED))) ||
        !kernel_open_file_speculative_read_allowed(file)) return false;
    uint64_t page = (offset >> BOAROS_PAGE_SHIFT) + 1;
    KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
    uint64_t header = file->positioned_read_header;
    unsigned matches = file->positioned_read_matches;
    /* Repeated sub-page reads can be record headers. Train only when a
     * substantial demand follows in the same page, including overlapping reads. */
    if (!small && header == page) {
        if (matches < 4) matches++;
    } else if (header && header != page && matches) matches--;
    file->positioned_read_matches = matches;
    __atomic_store_n(&file->positioned_read_header,small ? page : 0,__ATOMIC_RELAXED);
    return small && matches >= 2;
}

static inline int follows_read_end(unsigned state,uint64_t end,uint64_t offset)
{
    /* Small relative seeks can keep the sequential read state. */
    return end==offset || ((state&READ_FORWARD_SEEK) && offset>end && offset-end<=16384U);
}

#if BOAROS_PAGE_CACHE_WIDE_READ
unsigned kernel_open_file_read_wide_window(const struct kernel_open_file_description *file,
    uint64_t offset, size_t length)
{
    uint32_t advice = __atomic_load_n(&file->read_advice, __ATOMIC_RELAXED);
    size_t minimum = BOAROS_PAGE_CACHE_READAHEAD_PAGES * BOAROS_PAGE_SIZE;
    if (advice & KERNEL_READ_SEQUENTIAL) minimum *= 2U;
    if ((advice & (KERNEL_READ_RANDOM | KERNEL_READ_NOREUSE)) ||
        length < minimum || (offset & BOAROS_PAGE_MASK))
        return 0;
    unsigned state = __atomic_load_n(&file->read_sequential, __ATOMIC_RELAXED);
    if (!(state & READ_WIDE) || (state & READ_FORWARD_SEEK) ||
        __atomic_load_n(&file->read_end, __ATOMIC_RELAXED) != offset)
        return 0;
    return state & READ_WIDE_TRAINED ?
        KERNEL_OPEN_FILE_WIDE_STREAM_TRAINED : KERNEL_OPEN_FILE_WIDE_STREAM_START;
}
#endif

#if BOAROS_PAGE_SIZE > 4096
int kernel_open_file_read_forward_window(const struct kernel_open_file_description *file,uint64_t offset)
{
    unsigned state=__atomic_load_n(&file->read_sequential,__ATOMIC_RELAXED);
    return (state&READ_FORWARD_SEEK) &&
        offset>__atomic_load_n(&file->read_end,__ATOMIC_RELAXED) &&
        kernel_open_file_speculative_read_allowed(file);
}
#endif

static uint64_t reset_read_prediction_locked(struct kernel_open_file_description *file)
{
    uint64_t cookie = file->readahead_cookie;
    file->readahead_cookie = 0;
    __atomic_store_n(&file->read_sequential, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&file->read_end, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&file->readahead_end,0,__ATOMIC_RELAXED);
    __atomic_store_n(&file->readahead_pages,0,__ATOMIC_RELAXED);
    return cookie;
}

static uint64_t seek_relative_prediction_locked(struct kernel_open_file_description *file,
    uint64_t offset)
{
    if (file->read_sequential && offset >= file->offset &&
        follows_read_end(READ_FORWARD_SEEK,__atomic_load_n(&file->read_end,__ATOMIC_RELAXED),offset)) {
        __atomic_store_n(&file->read_sequential,READ_TRACKED|READ_FORWARD_SEEK,__ATOMIC_RELAXED);
        return 0;
    }
    return reset_read_prediction_locked(file);
}
#endif

static void reset_read_prediction(struct kernel_open_file_description *file)
{
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    uint64_t cookie;
    {
        KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
        cookie = reset_read_prediction_locked(file);
    }
    if (cookie) kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file),cookie);
#else
    (void)file;
#endif
}

static inline int seek_regular_if_idle(struct kernel_open_file_description *file,
    int64_t offset, bool relative, int64_t *result)
{
    /* With no outstanding position owner, the update can finish under the
     * lock metadata. A competing owner or cancellation uses the full path. */
    if (kernel_rwlock_busy_locked(&file->offset_lock.lock, 1)) return 0;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (file->readahead_cookie) return 0;
#endif
    int64_t target = offset;
    if ((relative && __builtin_add_overflow((int64_t)file->offset, offset, &target)) || target < 0) {
        *result = -KERNEL_EINVAL;
        return 1;
    }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (relative) (void)seek_relative_prediction_locked(file, (uint64_t)target);
    else (void)reset_read_prediction_locked(file);
#endif
    file->offset = (uint64_t)target;
    *result = target;
    return 1;
}

int kernel_open_file_try_seek_regular(struct kernel_open_file_description *file,
    int64_t offset, bool relative, int64_t *result)
{
    KERNEL_RAW_SCOPE(position, &file->offset_lock.lock.metadata);
    return seek_regular_if_idle(file, offset, relative, result);
}

#if BOAROS_MAX_CPUS == 1
int kernel_open_file_try_seek_regular_irqs_off(struct kernel_open_file_description *file,
    int64_t offset, bool relative, int64_t *result)
{
    return seek_regular_if_idle(file, offset, relative, result);
}
#endif

int kernel_open_file_advise(struct kernel_open_file_description *file,int64_t offset,
    int64_t length,int advice,int explicit_readahead)
{
    if (file->kind==KERNEL_OPEN_FILE_KIND_PATH) return -KERNEL_EBADF;
    if (explicit_readahead) {
        if (!kernel_open_file_readable(file)) return -KERNEL_EBADF;
        if (file->kind!=KERNEL_OPEN_FILE_KIND_REGULAR) return -KERNEL_EINVAL;
    } else if (file->kind==KERNEL_OPEN_FILE_KIND_PIPE) return -KERNEL_ESPIPE;
    if (offset<0 || length<0 || advice<0 || advice>5) return -KERNEL_EINVAL;
    /* Memory files have no swap or reclaimable backing cache, as on Linux's
     * noop BDI. Generated and pathless objects likewise have no page-cache action. */
    if (file->kind!=KERNEL_OPEN_FILE_KIND_REGULAR || kernel_open_file_memory_backed(file) ||
        kernel_vfs_file_generated(&file->file)) return 0;
    if (advice==0 || advice==1 || advice==2 || advice==5) {
        {
            KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
            uint32_t policy=file->read_advice;
            if (advice==0) policy=0;
            else if (advice==1) policy|=KERNEL_READ_RANDOM;
            else if (advice==2) policy=(policy|KERNEL_READ_SEQUENTIAL)&~KERNEL_READ_RANDOM;
            else policy|=KERNEL_READ_NOREUSE;
            __atomic_store_n(&file->read_advice,policy,__ATOMIC_RELAXED);
        }
        if (advice!=5) reset_read_prediction(file);
        return 0;
    }
    struct kernel_page_cache *cache=kernel_vfs_file_page_cache(&file->file);
    struct kernel_vfs_node *node=kernel_vfs_file_node(kernel_vfs_data_file(&file->file));
    if (!cache || !node) return 0;
    uint64_t start=(uint64_t)offset,end=length?(uint64_t)offset+(uint64_t)length:UINT64_MAX;
    if (end>INT64_MAX) end=UINT64_MAX;
    if (advice==3) {
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        uint64_t size=kernel_vfs_node_size(node);
        if (end>size) end=size;
        if (start<end) {
            uint64_t first=start>>BOAROS_PAGE_SHIFT,pages=((end-1)>>BOAROS_PAGE_SHIFT)-first+1;
            if (pages>BOAROS_PAGE_CACHE_READAHEAD_PAGES) {
                unsigned window=KERNEL_PAGE_CACHE_STREAM_BASE_PAGES-first%KERNEL_PAGE_CACHE_STREAM_BASE_PAGES;
                if (pages>window) pages=window;
                kernel_page_cache_prefetch_explicit(cache,node,first,(unsigned)pages);
            } else {
                (void)kernel_page_cache_readahead(cache,node,first,(unsigned)pages,0,0);
            }
        }
#endif
        return 0;
    }
    kernel_page_cache_hint_writeback(cache,node,start,end);
    uint64_t size=kernel_vfs_node_size(node);
    uint64_t first=(start>>BOAROS_PAGE_SHIFT)+!!(start&BOAROS_PAGE_MASK);
    uint64_t after=end>>BOAROS_PAGE_SHIFT;
    if (end==size && (end&BOAROS_PAGE_MASK)) after++;
    if (first<after) kernel_page_cache_dontneed(cache,node,first,after-1);
    return 0;
}

#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
void kernel_open_file_read_begin(struct kernel_open_file_description *file, uint64_t offset)
{
    if (!file || !open_file_live(file)) return;
    unsigned state=__atomic_load_n(&file->read_sequential,__ATOMIC_RELAXED);
    if (!state || follows_read_end(state,__atomic_load_n(&file->read_end,__ATOMIC_RELAXED),offset)) return;
    uint64_t cancel=0;
    {
        KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
        if (file->read_sequential && !follows_read_end(file->read_sequential,__atomic_load_n(&file->read_end,__ATOMIC_RELAXED),offset)) {
            cancel=file->readahead_cookie;
            file->readahead_cookie = 0;
            __atomic_store_n(&file->read_sequential, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&file->readahead_end, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&file->readahead_pages, 0, __ATOMIC_RELAXED);
        }
    }
    if (cancel) kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file),cancel);
}
#if defined(__loongarch__) || BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP
unsigned kernel_open_file_read_demand_pages(const struct kernel_open_file_description *file)
{
    return __atomic_load_n(&file->readahead_pages, __ATOMIC_RELAXED);
}

static void read_progress(struct kernel_open_file_description *file,
    uint64_t offset, size_t count, int cache_miss, bool positioned)
#else
void kernel_open_file_read_progress(struct kernel_open_file_description *file,
    uint64_t offset,size_t count,int cache_miss)
#endif
{
    if (!count || !file || (!cache_miss && !__atomic_load_n(&file->read_sequential,__ATOMIC_RELAXED))) return;
    uint32_t policy=__atomic_load_n(&file->read_advice,__ATOMIC_RELAXED);
    if (policy&KERNEL_READ_RANDOM) return;
    unsigned maximum=BOAROS_PAGE_CACHE_READAHEAD_PAGES*((policy&KERNEL_READ_SEQUENTIAL)?2U:1U);
    if (!open_file_live(file) || file->kind!=KERNEL_OPEN_FILE_KIND_REGULAR ||
        kernel_open_file_memory_backed(file) || kernel_vfs_file_generated(&file->file)) return;
    if (kernel_vfs_data_file(&file->file)!=&file->file) return;
    const size_t demand_window=maximum*BOAROS_PAGE_SIZE<16384U?16384U:maximum*BOAROS_PAGE_SIZE;
    const bool wide=count>=demand_window && !(policy&KERNEL_READ_NOREUSE);
    if (count>=demand_window && !wide) {reset_read_prediction(file);return;}
    if (offset>UINT64_MAX-count) __builtin_trap();
#if BOAROS_USER_SMP
    if (positioned && count>=1024U && count<=BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK) &&
        !(policy&KERNEL_READ_NOREUSE)) {
        uint64_t cancel=0;
        bool own=false;
        const unsigned limit =
#if defined(__loongarch__)
            KERNEL_PAGE_CACHE_WIDE_STREAM_PAGES;
#else
            KERNEL_PAGE_CACHE_STREAM_PAGES;
#endif
        {
            KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
            if (file->read_advice!=policy) return;
            unsigned state=file->read_sequential;
            uint64_t last_end=__atomic_load_n(&file->read_end,__ATOMIC_RELAXED);
            bool follows=!(state&(READ_FORWARD_SEEK|READ_WIDE)) && last_end==offset;
            if ((state&READ_POSITIONED_DEMAND) && follows) {
                if (cache_miss) {
                    unsigned pages=file->readahead_pages;
                    pages=pages ? pages*4U : 16U;
                    if (pages>limit) pages=limit;
                    __atomic_store_n(&file->readahead_pages,pages,__ATOMIC_RELAXED);
                }
                __atomic_store_n(&file->read_end,offset+count,__ATOMIC_RELAXED);
                own=true;
            } else if ((cache_miss && !offset) || (state && follows)) {
                /* Caller owns the cold misses of a sequential positioned stream
                 * directly, avoiding background readahead worker contention. */
                cancel=file->readahead_cookie;
                file->readahead_cookie=0;
                __atomic_store_n(&file->readahead_end,0,__ATOMIC_RELAXED);
                __atomic_store_n(&file->readahead_pages,16U,__ATOMIC_RELAXED);
                __atomic_store_n(&file->read_end,offset+count,__ATOMIC_RELAXED);
                __atomic_store_n(&file->read_sequential,READ_TRACKED|READ_POSITIONED_DEMAND|
                    READ_NARROW_STREAM,__ATOMIC_RELAXED);
                own=true;
            }
        }
        if (cancel) kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file),cancel);
        if (own) return;
    }
#endif
#if BOAROS_MAX_CPUS == 1
    if (positioned && count>512U && count<=BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK) &&
        !(policy&KERNEL_READ_NOREUSE) &&
        (__atomic_load_n(&file->read_sequential,__ATOMIC_RELAXED)&READ_NARROW_STREAM)) {
        uint64_t cancel=0;
        bool own=false;
        {
            KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
            if (file->read_advice!=policy) return;
            if ((file->read_sequential&READ_NARROW_STREAM) && __atomic_load_n(&file->read_end,__ATOMIC_RELAXED)==offset) {
                /* The caller can fill the next miss in an established
                 * stream. In-flight pages keep their existing producer. */
                cancel=file->readahead_cookie;
                file->readahead_cookie=0;
                __atomic_store_n(&file->readahead_end,0,__ATOMIC_RELAXED);
                __atomic_store_n(&file->readahead_pages,0,__ATOMIC_RELAXED);
                __atomic_store_n(&file->read_end,offset+count,__ATOMIC_RELAXED);
                __atomic_store_n(&file->read_sequential,READ_TRACKED|READ_POSITIONED_DEMAND|
                    READ_NARROW_STREAM,__ATOMIC_RELAXED);
                own=true;
            }
        }
        if (cancel) kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file),cancel);
        if (own) return;
    }
#endif
#if BOAROS_PAGE_CACHE_WIDE_READ
    if (positioned && wide && !(offset & BOAROS_PAGE_MASK)) {
        /* An aligned stream advances its own missing run. An old worker
         * window from a different access pattern must not compete for it. */
        uint64_t cancel;
        {
            KERNEL_RAW_SCOPE(prediction, &file->offset_lock.lock.metadata);
            if (file->read_advice != policy) return;
            cancel = file->readahead_cookie;
            file->readahead_cookie = 0;
            __atomic_store_n(&file->readahead_end,0,__ATOMIC_RELAXED);
            __atomic_store_n(&file->readahead_pages,0,__ATOMIC_RELAXED);
            unsigned training = (file->read_sequential & READ_WIDE) && __atomic_load_n(&file->read_end,__ATOMIC_RELAXED) == offset ?
                READ_WIDE_TRAINED : 0;
            __atomic_store_n(&file->read_end, offset + count, __ATOMIC_RELAXED);
            __atomic_store_n(&file->read_sequential, READ_TRACKED | READ_WIDE | training, __ATOMIC_RELAXED);
        }
        if (cancel) kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file), cancel);
        return;
    }
#endif
    unsigned initial=BOAROS_PAGE_CACHE_READAHEAD_PAGES<16384U/BOAROS_PAGE_SIZE?
        BOAROS_PAGE_CACHE_READAHEAD_PAGES:16384U/BOAROS_PAGE_SIZE;
#if BOAROS_USER_SMP
    const bool aligned_narrow = !wide && count >= 4096U && !(offset & 4095U) &&
        !(policy & KERNEL_READ_NOREUSE);
    if (aligned_narrow && initial < BOAROS_PAGE_CACHE_READAHEAD_PAGES)
        initial = BOAROS_PAGE_CACHE_READAHEAD_PAGES;
#else
    const bool aligned_narrow = false;
#endif
    if (wide) {
        maximum = BOAROS_USER_SMP ? KERNEL_PAGE_CACHE_STREAM_PAGES : KERNEL_PAGE_CACHE_STREAM_BASE_PAGES;
        initial = maximum / 2U;
    }
    uint64_t cancel=0,cookie=0,end=offset+count,previous_end=0;
    uint64_t next_unread=(end>>BOAROS_PAGE_SHIFT)+!!(end&BOAROS_PAGE_MASK);
    uint64_t ahead_first=next_unread,consumed=0;
    unsigned pages=initial;int queue;
    {
        KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
        if (file->read_advice!=policy) return;
        uint64_t last_end=__atomic_load_n(&file->read_end,__ATOMIC_RELAXED);
        unsigned state=file->read_sequential;
        int sequential=state && !(state&READ_POSITIONED_DEMAND) &&
            !!(state&READ_WIDE)==wide && follows_read_end(state,last_end,offset);
        if (!sequential) {
            cancel = file->readahead_cookie;
            file->readahead_cookie = 0;
            __atomic_store_n(&file->readahead_end, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&file->readahead_pages, initial, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&file->read_end,end,__ATOMIC_RELAXED);
        previous_end=file->readahead_end;cookie=file->readahead_cookie;
        pages=file->readahead_pages?file->readahead_pages:initial;
        /* A sustained run of small reads can use the same streaming window
         * as a large read. Train through the normal window before growing. */
        bool stream=wide || (sequential && previous_end && pages>=maximum &&
            !(state&READ_FORWARD_SEEK) && !(policy&KERNEL_READ_NOREUSE));
        bool tail=BOAROS_USER_SMP && sequential && (state&READ_TAIL_COVERED) &&
            next_unread<=previous_end;
        __atomic_store_n(&file->read_sequential,READ_TRACKED|
            (wide?READ_WIDE:stream?READ_NARROW_STREAM:0)|
            (tail?READ_TAIL_COVERED:0),__ATOMIC_RELAXED);
        if (stream) maximum = (wide && !BOAROS_USER_SMP) ?
            KERNEL_PAGE_CACHE_STREAM_BASE_PAGES : KERNEL_PAGE_CACHE_STREAM_PAGES;
        if (pages>maximum) pages=maximum;
        /* Queue the successor while the reader is still consuming the
         * current window. The active job owns its original range. */
        if ((stream || (aligned_narrow && sequential && !(state&READ_FORWARD_SEEK))) &&
            previous_end>next_unread) {
            uint64_t lead=((count-1)>>BOAROS_PAGE_SHIFT)+1;
            if ((BOAROS_USER_SMP || !wide || pages==maximum) && lead<pages/2U) lead=pages/2U;
            if (previous_end-next_unread<=lead) ahead_first=previous_end;
        }
        queue=!tail && sequential && ahead_first>=previous_end &&
            (previous_end || (end>>BOAROS_PAGE_SHIFT)>(last_end>>BOAROS_PAGE_SHIFT));
#if BOAROS_USER_SMP
        if (!queue && wide && !sequential && !offset && cache_miss && !previous_end) {
            queue = 1;
            pages = initial;
        }
#endif
        if (sequential && !(state&READ_FORWARD_SEEK)) consumed=end>>BOAROS_PAGE_SHIFT;
#if BOAROS_PAGE_SIZE > 4096
        /* A short relative scan fills neighbours in the caller when it
         * misses. Do not wake a second producer for the same scan. */
        if ((state&READ_FORWARD_SEEK) && offset>last_end &&
            count<=BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK)) queue=0;
#endif
        if (queue && previous_end && pages<maximum) {
            unsigned growth = 2;
#if defined(__riscv) && BOAROS_USER_SMP
            if (!stream && !aligned_narrow && offset == last_end && count >= 1024U &&
                count < BOAROS_PAGE_SIZE && !(policy & KERNEL_READ_NOREUSE))
                growth = 4;
#endif
            pages *= growth;
            if (pages > maximum) pages = maximum;
        }
    }
    struct kernel_page_cache *cache=kernel_vfs_file_page_cache(&file->file);
    if (cancel) kernel_page_cache_cancel_readahead(cache,cancel);
    if (queue) {
        struct kernel_vfs_node *node=kernel_vfs_file_node(&file->file);
        if (!cache || !node) return;
        uint64_t size=BOAROS_USER_SMP ? kernel_vfs_node_size(node) : 0;
        uint64_t eof=(size>>BOAROS_PAGE_SHIFT)+!!(size&BOAROS_PAGE_MASK);
        /* The final window can still be preparing or loading when its
         * successor reaches EOF. Keep its producer and coverage. */
        if (BOAROS_USER_SMP && ahead_first>=eof) return;
        unsigned submitted=pages;
#if BOAROS_USER_SMP
        /* Keep the end of mature windows aligned to the original stream
         * unit. One shortened window avoids carrying a small suffix into
         * every subsequent batch when the stream began inside that unit. */
        if (!wide && pages>KERNEL_PAGE_CACHE_STREAM_BASE_PAGES)
            submitted-=(unsigned)(ahead_first%KERNEL_PAGE_CACHE_STREAM_BASE_PAGES);
#endif
        struct kernel_page_cache_prediction published=kernel_page_cache_readahead(cache,
            node,ahead_first,submitted,cookie,consumed);
        int keep;
        {
            KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
            keep = file->read_advice == policy && file->read_sequential &&
                __atomic_load_n(&file->read_end, __ATOMIC_RELAXED) == end &&
                file->readahead_cookie == cookie;
            if (keep) {
                file->readahead_cookie = published.cookie;
                __atomic_store_n(&file->readahead_end, published.end, __ATOMIC_RELAXED);
                if (published.end > previous_end)
                    __atomic_store_n(&file->readahead_pages, pages, __ATOMIC_RELAXED);
                else if (!published.cookie)
                    __atomic_store_n(&file->readahead_pages, initial, __ATOMIC_RELAXED);
                if (BOAROS_USER_SMP && published.end>=eof)
                    __atomic_store_n(&file->read_sequential,file->read_sequential|READ_TAIL_COVERED,
                        __ATOMIC_RELAXED);
            }
        }
        if (!keep && published.cookie && published.cookie!=cookie)
            kernel_page_cache_cancel_readahead(cache,published.cookie);
    }
}
#if defined(__loongarch__) || BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP
void kernel_open_file_read_progress(struct kernel_open_file_description *file,
    uint64_t offset, size_t count, int cache_miss)
{
    read_progress(file, offset, count, cache_miss, false);
}

void kernel_open_file_positioned_read_progress(struct kernel_open_file_description *file,
    uint64_t offset, size_t count, int cache_miss)
{
    read_progress(file, offset, count, cache_miss, true);
}
#endif

#endif

static uint32_t next_socket_proc_identity = 1U;

/* Linux anon_inode_getfile users share one inode across descriptor kinds.
 * Sockets, pipes and pidfs/mqueue objects each have their own real inode. */
struct kernel_flock_identity *kernel_open_file_flock_identity(
    struct kernel_open_file_description *file)
{
    if (file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE)
        return kernel_mqueue_flock_identity(file);
    struct kernel_vfs_node *node=kernel_vfs_file_node(&file->file);
    if (node) return &node->flock_identity;
    switch (file->kind) {
    case KERNEL_OPEN_FILE_KIND_PIPE: return &file->pipe->flock_identity;
    case KERNEL_OPEN_FILE_KIND_EPOLL:
    case KERNEL_OPEN_FILE_KIND_EVENTFD:
    case KERNEL_OPEN_FILE_KIND_TIMERFD:
    case KERNEL_OPEN_FILE_KIND_FS_CONTEXT:
    case KERNEL_OPEN_FILE_KIND_BPF:
    case KERNEL_OPEN_FILE_KIND_INOTIFY:
    case KERNEL_OPEN_FILE_KIND_FANOTIFY:
    case KERNEL_OPEN_FILE_KIND_USERFAULTFD:
    case KERNEL_OPEN_FILE_KIND_IO_URING:
    case KERNEL_OPEN_FILE_KIND_SECCOMP:
    case KERNEL_OPEN_FILE_KIND_SIGNALFD: return kernel_flock_anonymous_identity();
    case KERNEL_OPEN_FILE_KIND_PIDFD: return kernel_pidfd_flock_identity(file);
    case KERNEL_OPEN_FILE_KIND_CONSOLE: return kernel_flock_bootstrap_console_identity();
    default: return &file->flock_identity;
    }
}

struct kernel_vfs_path *kernel_open_file_path(
    const struct kernel_open_file_description *description)
{
    return open_file_live(description) ?
        (description->mapping_path ? description->mapping_path : description->file.path) : NULL;
}

static void release_record_locks(struct kernel_open_file_description *file)
{
    if (!file->record_locks) return;
    struct kernel_vfs_node *node = kernel_open_file_node(file);
    if (!node) __builtin_trap();
    kernel_record_lock_release(kernel_vfs_node_record_locks(node),
                               &file->record_locks, file->heap);
}

static void initialize_description_owner(struct kernel_open_file_description *file,
    struct kernel_heap *heap)
{
    file->heap = heap;
    file->references = 1U;
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    file->offset_lock.lock.metadata.rank = KERNEL_RAW_RANK_OPEN_FILE;
    file->credentials = kernel_credentials_get(kernel_credentials_current());
}

static void initialize_path_metadata(struct kernel_open_file_description *file)
{
    file->observed_mount_error = kernel_vfs_mount_error_sequence(file->file.mount);
    if (file->kind==KERNEL_OPEN_FILE_KIND_GENERATED && kernel_procfs_ipc_file(&file->file)) {
        file->ipc_proc_namespace=kernel_namespace_get(kernel_task_ipc_namespace());
        file->ipc_proc_pid_view=kernel_proc_view_acquire();
    }
    file->observed_writeback_error = kernel_vfs_error_sequence(&file->file);
}

static void initialize_path_description(struct kernel_open_file_description *file,
    struct kernel_heap *heap)
{
    initialize_description_owner(file, heap);
    initialize_path_metadata(file);
}

static int initialize_generated_path(struct kernel_open_file_description *file, struct kernel_heap *heap)
{
    if (file->kind != KERNEL_OPEN_FILE_KIND_PATH && kernel_vfs_file_generated(&file->file)) {
        file->kind = KERNEL_OPEN_FILE_KIND_GENERATED;
        if (kernel_vfs_file_control_open_credentials(&file->file))
            file->cgroup_namespace=kernel_namespace_get(kernel_cgroup_namespace_current());
        int error = kernel_procfs_shm_limits_open(&file->file, &file->proc_shm_limits);
        if (error || file->proc_shm_limits) return error;
        error = kernel_procfs_user_map_open(&file->file, &file->proc_user_map);
        if (error || file->proc_user_map) return error;
        if (kernel_procfs_kpageflags_file(&file->file))
            file->proc_page_stream = KERNEL_PROC_PAGE_STREAM_FLAGS;
        else {
            struct kernel_mm_pagemap *view = NULL;
            int error = kernel_procfs_pagemap_open(&file->file, heap, &view);
            if (error) return error;
            if (view) {
                file->proc_pagemap = view;
                file->proc_page_stream = KERNEL_PROC_PAGE_STREAM_PAGEMAP;
            }
        }
    }
    return 0;
}

void kernel_open_file_init_cached(struct kernel_open_file_description *file,
    struct kernel_heap *heap, enum kernel_open_file_kind kind, bool recycled)
{
    if (!recycled) {
        file->cleanup_next = NULL;
        const size_t tail = offsetof(struct kernel_open_file_description, offset);
        memset((uint8_t *)file + tail, 0, sizeof(*file) - tail);
        file->heap = heap;
        file->references = 1U;
        kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
        file->offset_lock.lock.metadata.rank = KERNEL_RAW_RANK_OPEN_FILE;
    } else {
        file->cleanup_next = NULL;
        file->heap = heap;
        file->offset = 0;
        file->proc_identity = 0;
        file->open_flags = 0;
        file->references = 1U;
        file->vfs_closed = 0;
        file->notify_opened = 0;
        file->read_advice = 0;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        file->read_end = 0;
        file->readahead_cookie = 0;
        file->readahead_end = 0;
        file->positioned_read_header = 0;
        file->readahead_pages = 0;
        file->read_sequential = 0;
        file->positioned_read_matches = 0;
#endif
    }
    file->kind = kind;
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    file->observed_mount_error = kernel_vfs_mount_error_sequence(file->file.mount);
    file->observed_writeback_error = kernel_vfs_error_sequence(&file->file);
}

static int finish_path_open(struct kernel_open_file_description *file, struct kernel_heap *heap)
{
    int error = initialize_generated_path(file, heap);
    if (error) {
        if (kernel_vfs_close(&file->file)) __builtin_trap();
        return error;
    }
    initialize_path_description(file, heap);
    return 0;
}

int kernel_open_file_mapping_backing(struct kernel_open_file_description **owner)
{
    struct kernel_open_file_description *file=*owner;
    if (kernel_vfs_data_file(&file->file)==&file->file) return 0;
    struct kernel_vfs_path *path=kernel_vfs_backing_path(&file->file);
    if (!path) return -KERNEL_EOVERFLOW;
    struct kernel_open_file_description *backing=NULL;
    int error=kernel_heap_allocate_zeroed(file->heap,1,sizeof(*backing),(void **)&backing) ?
        -KERNEL_ENOMEM : kernel_vfs_path_open(path,&backing->file);
    if (kernel_vfs_path_release(&path)) __builtin_trap();
    if (error) {
        if (backing) kernel_heap_release(file->heap,backing);
        return error;
    }
    initialize_path_description(backing,file->heap);
    backing->open_flags=kernel_open_file_flags(file);
    if (backing->open_flags&3U) error=kernel_vfs_file_acquire_write(&backing->file);
    if (!error) {
        error=kernel_vfs_path_acquire(file->file.path);
        if (!error) backing->mapping_path=file->file.path;
    }
    if (error) {
        if (kernel_open_file_release(&backing)) __builtin_trap();
        return error;
    }
    if (kernel_open_file_release(owner)) __builtin_trap();
    *owner=backing;
    return 0;
}

int kernel_open_file_mapping_noexec(const struct kernel_open_file_description *file)
{
    const struct kernel_vfs_mount *view=file->mapping_path ?
        kernel_vfs_path_mount(file->mapping_path) : file->file.mount;
    return view->noexec;
}

int kernel_files_open_fanotify_event(struct kernel_files *files, struct kernel_vfs_path **path,
    bool take_path, unsigned flags, struct kernel_open_file_description **owner)
{
    struct kernel_heap *heap = files->heap;
    struct kernel_open_file_description *file;
    enum kernel_heap_status allocation = kernel_heap_allocate_zeroed(heap, 1,
        sizeof(*file), (void **)&file);
    if (allocation != KERNEL_HEAP_STATUS_OK)
        return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;

    initialize_description_owner(file, heap);
    file->vfs_closed = 1;
    *owner = file;
    /* Like dentry_open_nonotify(), open this already owned path without
     * pathname resolution. The event group's privilege and mark permissions
     * qualify passing the resulting descriptor to its reader. The request
     * owns this description even if a later qualification blocks. */
    int error = kernel_vfs_fanotify_open(path, take_path, &file->file, &file->vfs_closed);
    if (error) return error;
    if ((file->file.mode & KERNEL_VFS_S_IFMT) == KERNEL_VFS_S_IFDIR)
        file->kind = KERNEL_OPEN_FILE_KIND_DIRECTORY;
    error = initialize_generated_path(file, heap);
    if (error) return error;
    initialize_path_metadata(file);

    if (flags & 04000000U) flags |= 010000U; /* __O_SYNC implies O_DSYNC. */
    file->open_flags = flags & ~02000000U;
    if (flags&3U) {
        error=kernel_vfs_file_acquire_write(&file->file);
        if (error) return error;
    }
    return kernel_vfs_lease_open(&file->file,flags&3U,flags&KERNEL_FILES_O_NONBLOCK);
}

static enum kernel_open_file_status create_open_file(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result,
    int follow_final)
{
    struct kernel_open_file_description *file;
    enum kernel_heap_status heap_status;
    int result;

    if (heap == 0 || mount == 0 || path == 0 || owner == 0 ||
        *owner != 0 || linux_result == 0) {
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    }
    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*file),
                                              (void **)&file);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        if (heap_status == KERNEL_HEAP_STATUS_EMPTY) {
            *linux_result = -KERNEL_ENOMEM;
            return KERNEL_OPEN_FILE_STATUS_OK;
        }
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    result = follow_final
                 ? kernel_vfs_open(mount, path, &file->file)
                 : kernel_vfs_open_nofollow(mount, path, &file->file);
    if (!result) result = finish_path_open(file, heap);
    if (result != 0) {
        file->heap = heap;
        file->vfs_closed = 1U;
        kernel_heap_release(heap, file);
        *linux_result = result;
        return KERNEL_OPEN_FILE_STATUS_OK;
    }
    *owner = file;
    *linux_result = 0;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

int kernel_open_file_create_path(struct kernel_heap *heap,struct kernel_vfs_path *path,
    struct kernel_vfs_mount *tree,struct kernel_open_file_description **owner)
{
    struct kernel_open_file_description *file=NULL;
    if(kernel_heap_allocate_zeroed(heap,1,sizeof(*file),(void **)&file))return -KERNEL_ENOMEM;
    int error=kernel_vfs_path_acquire(path);
    if(error){kernel_heap_release(heap,file);return error;}
    file->file.path=path;file->file.mount=kernel_vfs_path_mount(path);
    file->file.mode=kernel_vfs_path_mode(path);file->kind=KERNEL_OPEN_FILE_KIND_PATH;
    file->heap=heap;file->references=1;file->open_flags=010000000U;
    kernel_mutex_init(&file->offset_lock,10,(uintptr_t)file);
    file->offset_lock.lock.metadata.rank = KERNEL_RAW_RANK_OPEN_FILE;
    file->credentials=kernel_credentials_get(kernel_credentials_current());
    file->mount_tree=tree;*owner=file;return 0;
}

int kernel_open_file_create_memfd(struct kernel_files *files,const char *name,uint32_t flags,
    struct kernel_open_file_description **owner)
{
    struct kernel_heap *heap=files->heap;
    struct kernel_open_file_description *file=kernel_files_take_cached_description(files);
    bool reused=file!=NULL;
    if (!file) {
        enum kernel_heap_status status=kernel_heap_allocate(heap,sizeof(*file),(void **)&file);
        if (status) return status==KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    }
    file->file=(struct kernel_vfs_file){0};
    int result=kernel_tmpfs_memfd(heap,name,flags,&file->file);
    if (result) {
        kernel_heap_release(heap,file);
        return result;
    }
    /* The original pseudo file is writable without a writer lease. */
    kernel_open_file_init_cached(file,heap,KERNEL_OPEN_FILE_KIND_REGULAR,reused);
    file->open_flags=2U | KERNEL_FILES_O_LARGEFILE;
    *owner=file;
    return 0;
}

static void notify_exec_open(struct kernel_open_file_description *file)
{
    file->notify_opened = 1;
    kernel_vfs_notify_open(&file->file, &file->notify_backing, VFS_NOTIFY_OPEN | VFS_NOTIFY_OPEN_EXEC);
}

enum kernel_open_file_status kernel_open_file_create_at_storage(
    struct kernel_heap *heap, struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path,
    const struct kernel_vfs_open_request *request,
    struct kernel_open_file_storage *prealloc,
    struct kernel_open_file_description **owner, struct kernel_vfs_open_result *opened,
    int *linux_result)
{
    struct kernel_open_file_description *file = prealloc ? prealloc->storage : NULL;
    bool borrowed_storage = file != NULL;
    if (!heap || !start || !root || !request || !owner || *owner || !linux_result)
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    if (opened) *opened=(struct kernel_vfs_open_result){0};
    if (!file) {
        enum kernel_heap_status allocation = kernel_heap_allocate(heap, sizeof(*file), (void **)&file);
        if (allocation != KERNEL_HEAP_STATUS_OK) {
            if (allocation != KERNEL_HEAP_STATUS_EMPTY) return KERNEL_OPEN_FILE_STATUS_STATE;
            *linux_result = -KERNEL_ENOMEM;
            return KERNEL_OPEN_FILE_STATUS_OK;
        }
    }
    /* Reserve the description before any create effects. Path resolution
     * only uses the VFS file prefix; a failed lookup never uses the tail. */
    file->file = (struct kernel_vfs_file){0};
    int result = path ? kernel_vfs_open_at(start,root,path,request,&file->file,opened) :
        kernel_vfs_open_resolved(start, &file->file, request);
    if (!result && borrowed_storage && prealloc->recycled &&
        !(request->flags & KERNEL_VFS_OPEN_PATH_ONLY) &&
        (file->file.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFREG &&
        !kernel_vfs_file_generated(&file->file)) {
        /* The same clean storage as a cached lookup. Creation has already
         * filled the VFS file; keep the idle offset lock and reset its state. */
        kernel_open_file_init_cached(file,heap,KERNEL_OPEN_FILE_KIND_REGULAR,true);
    } else if (!result) {
        /* The owner initializer sets heap and constructs the offset lock. */
        file->cleanup_next = NULL;
        const size_t tail = offsetof(struct kernel_open_file_description, offset);
        memset((uint8_t *)file + tail, 0, sizeof(*file) - tail);
        if (request->flags & KERNEL_VFS_OPEN_PATH_ONLY) file->kind=KERNEL_OPEN_FILE_KIND_PATH;
        result = finish_path_open(file, heap);
    }
    if (result) {
        if (!borrowed_storage) kernel_heap_release(heap, file);
    } else {
        if (borrowed_storage) prealloc->storage = NULL;
        if (request->flags & KERNEL_VFS_OPEN_EXECUTABLE) notify_exec_open(file);
        *owner = file;
    }
    *linux_result = result;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_create_at(
    struct kernel_heap *heap, struct kernel_vfs_path *start,
    struct kernel_vfs_path *root, const char *path,
    const struct kernel_vfs_open_request *request,
    struct kernel_open_file_description **owner, struct kernel_vfs_open_result *opened,
    int *linux_result)
{
    return kernel_open_file_create_at_storage(heap, start, root, path, request,
        NULL, owner, opened, linux_result);
}

enum kernel_open_file_status kernel_open_file_create_executable_path(
    struct kernel_heap *heap, struct kernel_vfs_path *path,
    struct kernel_open_file_description **owner, int *linux_result)
{
    if (!heap || !path || !owner || *owner || !linux_result)
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    struct kernel_open_file_description *file;
    enum kernel_heap_status allocation = kernel_heap_allocate_zeroed(heap,
        1U, sizeof(*file), (void **)&file);
    if (allocation != KERNEL_HEAP_STATUS_OK) {
        if (allocation != KERNEL_HEAP_STATUS_EMPTY) return KERNEL_OPEN_FILE_STATUS_STATE;
        *linux_result = -KERNEL_ENOMEM;
        return KERNEL_OPEN_FILE_STATUS_OK;
    }
    int result = kernel_vfs_path_open_executable(path, &file->file);
    if (!result) result = finish_path_open(file, heap);
    if (result) kernel_heap_release(heap, file);
    else {
        notify_exec_open(file);
        *owner = file;
    }
    *linux_result = result;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_create(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result)
{
    return create_open_file(heap, mount, path, owner, linux_result, 1);
}

enum kernel_open_file_status kernel_open_file_create_nofollow(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result)
{
    return create_open_file(heap, mount, path, owner, linux_result, 0);
}

enum kernel_open_file_status kernel_open_file_create_mode(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    uint32_t mode,
    struct kernel_open_file_description **owner,
    int *linux_result)
{
    struct kernel_open_file_description *file;
    enum kernel_heap_status heap_status;
    int result;

    if (heap == 0 || mount == 0 || path == 0 || owner == 0 ||
        *owner != 0 || linux_result == 0) {
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    }
    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*file),
                                              (void **)&file);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        if (heap_status == KERNEL_HEAP_STATUS_EMPTY) {
            *linux_result = -KERNEL_ENOMEM;
            return KERNEL_OPEN_FILE_STATUS_OK;
        }
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    result = kernel_vfs_create(mount, path, mode, &file->file);
    if (result != 0) {
        file->heap = heap;
        file->vfs_closed = 1U;
        kernel_heap_release(heap, file);
        *linux_result = result;
        return KERNEL_OPEN_FILE_STATUS_OK;
    }
    file->heap = heap;
    file->references = 1U;
    file->observed_mount_error = kernel_vfs_mount_error_sequence(file->file.mount);
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    file->offset_lock.lock.metadata.rank = KERNEL_RAW_RANK_OPEN_FILE;
    file->kind = KERNEL_OPEN_FILE_KIND_REGULAR;
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    *owner = file;
    *linux_result = 0;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_create_executable(
    struct kernel_heap *heap,
    struct kernel_vfs_mount *mount,
    const char *path,
    struct kernel_open_file_description **owner,
    int *linux_result)
{
    struct kernel_open_file_description *file;
    enum kernel_heap_status heap_status;
    int result;

    if (heap == 0 || mount == 0 || path == 0 || owner == 0 ||
        *owner != 0 || linux_result == 0) {
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    }
    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*file),
                                              (void **)&file);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        if (heap_status == KERNEL_HEAP_STATUS_EMPTY) {
            *linux_result = -KERNEL_ENOMEM;
            return KERNEL_OPEN_FILE_STATUS_OK;
        }
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    result = kernel_vfs_open_executable(mount, path, &file->file);
    if (result != 0) {
        file->heap = heap;
        file->vfs_closed = 1U;
        kernel_heap_release(heap, file);
        *linux_result = result;
        return KERNEL_OPEN_FILE_STATUS_OK;
    }
    file->heap = heap;
    file->references = 1U;
    file->observed_mount_error = kernel_vfs_mount_error_sequence(file->file.mount);
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    file->offset_lock.lock.metadata.rank = KERNEL_RAW_RANK_OPEN_FILE;
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    notify_exec_open(file);
    *owner = file;
    *linux_result = 0;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_create_console(
    struct kernel_heap *heap,
    struct kernel_open_file_description **owner)
{
    struct kernel_open_file_description *file;
    enum kernel_heap_status heap_status;

    if (heap == 0 || owner == 0 || *owner != 0) {
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    }
    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*file),
                                              (void **)&file);
    if (heap_status == KERNEL_HEAP_STATUS_EMPTY) {
        return KERNEL_OPEN_FILE_STATUS_NO_MEMORY;
    }
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    file->heap = heap;
    file->references = 1U;
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    file->kind = KERNEL_OPEN_FILE_KIND_CONSOLE;
    file->device = kernel_char_device_lookup(UINT64_C(0x501));
    if (!file->device) __builtin_trap();
    file->open_flags = 2U;
    if (kernel_char_device_open(file, file->open_flags)) {
        kernel_heap_release(heap, file);
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    *owner = file;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_create_pipe(
    struct kernel_heap *heap,
    struct kernel_pipe *pipe,
    uint32_t endpoint,
    uint64_t flags,
    struct kernel_open_file_description **owner)
{
    struct kernel_open_file_description *file;
    enum kernel_heap_status heap_status;
    enum kernel_pipe_status pipe_status;

    if (heap == 0 || pipe == 0 || owner == 0 || *owner != 0 ||
        (endpoint != KERNEL_PIPE_ENDPOINT_READ &&
         endpoint != KERNEL_PIPE_ENDPOINT_WRITE &&
         endpoint != KERNEL_PIPE_ENDPOINT_BOTH)) {
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    }
    heap_status = kernel_heap_allocate_zeroed(heap,
                                              1U,
                                              sizeof(*file),
                                              (void **)&file);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return heap_status == KERNEL_HEAP_STATUS_EMPTY
                   ? KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                   : KERNEL_OPEN_FILE_STATUS_STATE;
    }
    /* Keep the description self-contained until endpoint acquisition commits. */
    file->heap = heap;
    file->vfs_closed = 1U;
    pipe_status = kernel_pipe_acquire_endpoint(pipe, endpoint);
    if (pipe_status != KERNEL_PIPE_STATUS_OK) {
        kernel_heap_release(heap, file);
        return pipe_status == KERNEL_PIPE_STATUS_NO_MEMORY
                   ? KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                   : KERNEL_OPEN_FILE_STATUS_STATE;
    }
    file->references = 1U;
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    file->kind = KERNEL_OPEN_FILE_KIND_PIPE;
    file->file.mode = KERNEL_VFS_S_IFIFO | UINT32_C(0000600);
    file->open_flags = (uint32_t)flags |
                       (endpoint == KERNEL_PIPE_ENDPOINT_WRITE ? 1U :
                        endpoint == KERNEL_PIPE_ENDPOINT_BOTH ? 2U : 0U);
    file->pipe = pipe;
    file->pipe_endpoint = (uint8_t)endpoint;
    file->vfs_closed = 0U;
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    *owner = file;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_create_socket(
    struct kernel_heap *heap, struct kernel_socket *socket,
    uint32_t flags, struct kernel_open_file_description **owner)
{
    struct kernel_open_file_description *file = 0;
    enum kernel_heap_status heap_status;
    if (heap == 0 || owner == 0 || *owner != 0)
        return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    heap_status = kernel_heap_allocate_zeroed(heap, 1U, sizeof(*file),
                                              (void **)&file);
    if (heap_status == KERNEL_HEAP_STATUS_EMPTY)
        return KERNEL_OPEN_FILE_STATUS_NO_MEMORY;
    if (heap_status != KERNEL_HEAP_STATUS_OK)
        return KERNEL_OPEN_FILE_STATUS_STATE;
    file->heap = heap;
    file->references = 1U;
    kernel_mutex_init(&file->offset_lock, 10, (uintptr_t)file);
    file->kind = KERNEL_OPEN_FILE_KIND_SOCKET;
    file->file.mode = KERNEL_VFS_S_IFSOCK | UINT32_C(0000777);
    file->open_flags = flags;
    file->socket = socket;
    do {
        file->proc_identity = __atomic_fetch_add(&next_socket_proc_identity,1,__ATOMIC_RELAXED);
    } while (!file->proc_identity);
    file->credentials = kernel_credentials_get(kernel_credentials_current());
    if (socket) kernel_socket_attach_file(socket, file);
    *owner = file;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

void kernel_open_file_take_socket(struct kernel_open_file_description *file,
    struct kernel_socket **owner)
{
    if (!open_file_live(file) || file->kind != KERNEL_OPEN_FILE_KIND_SOCKET ||
        file->socket || file->references != 1U || !owner || !*owner)
        __builtin_trap();
    file->socket = *owner;
    kernel_socket_attach_file(*owner, file);
    *owner = 0;
}

uint64_t kernel_open_file_pseudo_identity(
    const struct kernel_open_file_description *file)
{
    if (!open_file_live(file)) return 0U;
    if (file->kind==KERNEL_OPEN_FILE_KIND_NAMESPACE) return file->proc_identity;
    if (file->kind == KERNEL_OPEN_FILE_KIND_PIPE)
        return kernel_pipe_proc_identity(file->pipe);
    if (file->kind == KERNEL_OPEN_FILE_KIND_SOCKET)
        return file->proc_identity;
    if(file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        struct kernel_vfs_stat stat;
        if(kernel_mqueue_stat((struct kernel_open_file_description *)file,&stat))__builtin_trap();
        return stat.ino;
    }
    return 0U;
}

int kernel_open_file_pseudo_stat(
    const struct kernel_open_file_description *file,
    struct kernel_vfs_stat *stat)
{
    if (!open_file_live(file) || !stat || kernel_open_file_path(file))
        return -KERNEL_ENOTSUP;
    if (file->kind==KERNEL_OPEN_FILE_KIND_FS_CONTEXT || file->kind==KERNEL_OPEN_FILE_KIND_SECCOMP) {
        *stat=(struct kernel_vfs_stat){.mode=0600U,.nlink=1,
            .blksize=BOAROS_PAGE_SIZE};return 0;
    }
    if (file->kind==KERNEL_OPEN_FILE_KIND_NAMESPACE) {
        *stat=(struct kernel_vfs_stat){.mode=KERNEL_VFS_S_IFREG|0444U,.nlink=1,
            .ino=file->proc_identity,.blksize=BOAROS_PAGE_SIZE};
        return 0;
    }
    if (file->kind == KERNEL_OPEN_FILE_KIND_SECRETMEM) {
        *stat = (struct kernel_vfs_stat){.mode = KERNEL_VFS_S_IFREG | 0600U,
            .ino = file->proc_identity, .blksize = BOAROS_PAGE_SIZE,
            .size = __atomic_load_n(&file->file.size, __ATOMIC_ACQUIRE)};
        if (file->credentials) {
            stat->uid = file->credentials->fsuid;
            stat->gid = file->credentials->fsgid;
        }
        return 0;
    }
    uint32_t mode;
    uint64_t rdev = 0U;
    if(file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE)
        return kernel_mqueue_stat((struct kernel_open_file_description *)file,stat);
    if (file->kind == KERNEL_OPEN_FILE_KIND_PIPE)
        return kernel_pipe_stat(file->pipe, stat);
    else if (file->kind == KERNEL_OPEN_FILE_KIND_SOCKET)
        mode = __atomic_load_n(&file->file.mode,__ATOMIC_ACQUIRE);
    else if (file->kind == KERNEL_OPEN_FILE_KIND_PIDFD)
        mode = 0700U; /* pidfs getattr deliberately masks S_IFMT. */
    else if (file->kind == KERNEL_OPEN_FILE_KIND_BPF || file->kind == KERNEL_OPEN_FILE_KIND_INOTIFY ||
             file->kind == KERNEL_OPEN_FILE_KIND_FANOTIFY || file->kind == KERNEL_OPEN_FILE_KIND_EPOLL ||
             file->kind == KERNEL_OPEN_FILE_KIND_USERFAULTFD ||
             file->kind == KERNEL_OPEN_FILE_KIND_IO_URING ||
             file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD || file->kind == KERNEL_OPEN_FILE_KIND_TIMERFD ||
             file->kind == KERNEL_OPEN_FILE_KIND_SIGNALFD)
        mode = 0600U;
    else if (file->kind == KERNEL_OPEN_FILE_KIND_CONSOLE) {
        mode = KERNEL_VFS_S_IFCHR | 0600U;
        rdev = UINT64_C(0x501);
    } else return -KERNEL_ENOTSUP;
    *stat = (struct kernel_vfs_stat){
        .mode = mode,
        .nlink = 1U,
        .rdev = rdev,
        .size = kernel_open_file_size(file),
        .blksize = BOAROS_PAGE_SIZE,
    };
    if(file->kind==KERNEL_OPEN_FILE_KIND_PIDFD)stat->ino=kernel_pidfd_inode(file);
    if (file->kind == KERNEL_OPEN_FILE_KIND_SOCKET && file->credentials) {
        stat->uid=file->credentials->fsuid;
        stat->gid=file->credentials->fsgid;
    }
    return 0;
}

int kernel_open_file_pipe_pin(
    const struct kernel_open_file_description *source, uint32_t flags,
    struct kernel_open_file_pipe_pin *pin)
{
    if (!open_file_live(source) || !pin || pin->pipe ||
        source->kind != KERNEL_OPEN_FILE_KIND_PIPE) return -KERNEL_EINVAL;
    unsigned mode = flags & 3U;
    if (mode > 2U) return -KERNEL_EINVAL;
    struct kernel_vfs_stat stat;
    int result=kernel_pipe_stat(source->pipe,&stat);
    if (result) return result;
    /* proc 重新打开创建新权利，区别于保留旧 OFD 的 dup。 */
    result=kernel_vfs_dac_permission(stat.mode,stat.uid,stat.gid,
        mode==0U?4U:mode==1U?2U:6U,kernel_credentials_current());
    if (result) return result;
    uint32_t endpoint = mode == 0U ? KERNEL_PIPE_ENDPOINT_READ :
                        mode == 1U ? KERNEL_PIPE_ENDPOINT_WRITE :
                                     KERNEL_PIPE_ENDPOINT_BOTH;
    if (kernel_pipe_acquire_endpoint(source->pipe, endpoint) !=
        KERNEL_PIPE_STATUS_OK) return -KERNEL_EIO;
    pin->pipe = source->pipe;
    pin->endpoint = (uint8_t)endpoint;
    return 0;
}

int kernel_open_file_pipe_finish(struct kernel_heap *heap,
    struct kernel_open_file_pipe_pin *pin, uint32_t flags,
    struct kernel_open_file_description **owner)
{
    if (!heap || !pin || !pin->pipe || !owner || *owner)
        return -KERNEL_EINVAL;
    enum kernel_open_file_status status = kernel_open_file_create_pipe(heap,
        pin->pipe, pin->endpoint, flags, owner);
    if (kernel_pipe_release_endpoint(pin->pipe, pin->endpoint) !=
        KERNEL_PIPE_STATUS_OK) __builtin_trap();
    pin->pipe = 0;
    pin->endpoint = 0U;
    return status == KERNEL_OPEN_FILE_STATUS_OK ? 0 :
           status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
                                                          -KERNEL_EIO;
}

struct kernel_socket *kernel_open_file_socket(
    struct kernel_open_file_description *file)
{
    return open_file_live(file) && file->kind == KERNEL_OPEN_FILE_KIND_SOCKET
               ? file->socket : 0;
}

enum kernel_open_file_kind kernel_open_file_kind(
    const struct kernel_open_file_description *file)
{
    return file && (unsigned)file->kind < KERNEL_OPEN_FILE_KIND_COUNT ?
        file->kind : KERNEL_OPEN_FILE_KIND_REGULAR;
}

int kernel_open_file_supports_epoll(
    const struct kernel_open_file_description *file)
{
    if (file == 0) {
        return 0;
    }
    switch (file->kind) {
    case KERNEL_OPEN_FILE_KIND_BPF:
    case KERNEL_OPEN_FILE_KIND_RTC:
        return file->device && file->device->poll;
    case KERNEL_OPEN_FILE_KIND_MQUEUE:
    case KERNEL_OPEN_FILE_KIND_INOTIFY:
    case KERNEL_OPEN_FILE_KIND_FANOTIFY:
    case KERNEL_OPEN_FILE_KIND_SECCOMP:
    case KERNEL_OPEN_FILE_KIND_USERFAULTFD:
    case KERNEL_OPEN_FILE_KIND_IO_URING:
    case KERNEL_OPEN_FILE_KIND_PIDFD:
    case KERNEL_OPEN_FILE_KIND_SIGNALFD:
    case KERNEL_OPEN_FILE_KIND_TIMERFD:
    case KERNEL_OPEN_FILE_KIND_EVENTFD:
    case KERNEL_OPEN_FILE_KIND_PIPE:
    case KERNEL_OPEN_FILE_KIND_CONSOLE:
    case KERNEL_OPEN_FILE_KIND_EPOLL:
    case KERNEL_OPEN_FILE_KIND_SOCKET:
    case KERNEL_OPEN_FILE_KIND_RANDOM:
        return 1;
    default:
        return 0;
    }
}

enum kernel_open_file_status kernel_open_file_acquire(
    struct kernel_open_file_description *file)
{
    if (file == 0 || file->heap == 0) return KERNEL_OPEN_FILE_STATUS_STATE;
    uint32_t references = __atomic_load_n(&file->references, __ATOMIC_RELAXED);
    for (;;) {
        if (!references || references == UINT32_MAX) return KERNEL_OPEN_FILE_STATUS_STATE;
        /* 已有owner覆盖存活，不能从裸指针复活清理中的OFD。 */
        if (__atomic_compare_exchange_n(&file->references, &references, references + 1,
                1, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return KERNEL_OPEN_FILE_STATUS_OK;
    }
}

int kernel_open_file_io_requires_cpu0(const struct kernel_open_file_description *file)
{
    if (file && file->kind == KERNEL_OPEN_FILE_KIND_BLOCK) return 0;
    struct kernel_page_cache *cache = file ? kernel_vfs_file_page_cache(&file->file) : NULL;
    return cache && kernel_page_cache_needs_cpu0(cache);
}

#if BOAROS_MAX_CPUS > 1
struct close_call {
    struct kernel_open_file_description **owner;
    enum kernel_open_file_status status;
};
static void close_cpu0(void *argument)
{
    struct close_call *call = argument;
    call->status = kernel_open_file_release(call->owner);
}

static int close_is_local(const struct kernel_open_file_description *file)
{
    /* An accept reservation has no protocol state until it takes the child. */
    if (file->kind==KERNEL_OPEN_FILE_KIND_SOCKET && !file->socket) return 1;
    if (file->kind == KERNEL_OPEN_FILE_KIND_SECRETMEM) return !kernel_open_file_has_epoll_watches(file);
    if(file->mount_tree || file->ipc_proc_namespace || (file->kind==KERNEL_OPEN_FILE_KIND_NAMESPACE &&
        kernel_namespace_file(file)->type!=KERNEL_NS_UTS))return 0;
    if(file->kind==KERNEL_OPEN_FILE_KIND_NAMESPACE)return !kernel_open_file_has_epoll_watches(file);
    if(file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE)return 1;
    if(file->kind==KERNEL_OPEN_FILE_KIND_INOTIFY || file->kind==KERNEL_OPEN_FILE_KIND_BPF)return !kernel_open_file_has_epoll_watches(file);
    if (file->vfs_closed) return 1;
    const struct kernel_vfs_node *node = file->file.private_data;
    if (file->kind == KERNEL_OPEN_FILE_KIND_GENERATED && file->file.mount && !file->device &&
        !kernel_vfs_namespace_requires_cpu0(file->file.mount) &&
        !file->proc_page_stream && !file->cgroup_namespace && !file->proc_shm_limits &&
        !file->proc_user_map && !file->async_io && !file->record_locks &&
        !kernel_open_file_has_epoll_watches(file)) return 1;
    if (file->file.mount && (!kernel_vfs_namespace_requires_cpu0(file->file.mount) ||
        (node && node->memfd)) &&
        (((file->kind==KERNEL_OPEN_FILE_KIND_REGULAR || file->kind==KERNEL_OPEN_FILE_KIND_DIRECTORY ||
           file->kind==KERNEL_OPEN_FILE_KIND_PATH) && !file->device_opened) ||
         (file->device && file->device->stateless_io && !file->device->release)) &&
        !kernel_open_file_has_epoll_watches(file) &&
        !file->record_locks && !file->generated_ready) return 1;
    /* 无观察者的匿名端点由最后OFD owner就地结束，通知和等待借用
     * 沿管道短保护归还；有epoll登记或FIFO节点时继续走所属清理路径。 */
    if ((file->kind==KERNEL_OPEN_FILE_KIND_EVENTFD || file->kind==KERNEL_OPEN_FILE_KIND_TIMERFD ||
         file->kind==KERNEL_OPEN_FILE_KIND_SIGNALFD || file->kind==KERNEL_OPEN_FILE_KIND_PIDFD) &&
        !kernel_open_file_has_epoll_watches(file)) return 1;
    return file->kind==KERNEL_OPEN_FILE_KIND_PIPE && file->pipe && !file->pipe->fifo_node &&
        !file->file.private_data && !file->device_opened && !kernel_open_file_has_epoll_watches(file) &&
        !file->record_locks && !file->generated_ready;
}
#endif
static bool open_file_can_recycle(const struct kernel_open_file_description *file)
{
    return (file->kind == KERNEL_OPEN_FILE_KIND_REGULAR || file->kind == KERNEL_OPEN_FILE_KIND_PATH) &&
        !file->cleanup_next &&
        !file->device_opened && !file->device && !file->block && !file->block_window &&
        !file->pipe && !file->epoll && !file->socket && !kernel_open_file_has_epoll_watches(file) &&
        !file->record_locks && !file->async_io && !file->generated_ready &&
        !file->generated_data && !file->proc_page_stream &&
        !file->ipc_proc_namespace && !file->cgroup_namespace &&
        !file->proc_shm_limits && !file->proc_user_map &&
        !file->mount_tree && !file->notify_backing && !file->mapping_path &&
        !file->flock_owner.context && !file->flock_identity.context &&
        !file->offset_lock.lock.writer && !file->offset_lock.lock.readers &&
        !file->offset_lock.lock.pending_head && !file->offset_lock.lock.handoff_owner;
}

static enum kernel_open_file_status finish_close(struct kernel_open_file_description **owner,
    int first, int local, struct kernel_open_file_description **recycled)
{
    struct kernel_open_file_description *file=*owner;
    enum kernel_pipe_status pipe_status;
    KERNEL_SERVICE_SCOPE_IF(service, !local);
    if (!local) kernel_assert_service_context();
    bool recycle=false;
    if (first) {
        if (__atomic_load_n(&file->file.lease_owner,__ATOMIC_ACQUIRE))
            kernel_vfs_lease_release(&file->file);
        if (file->async_io) kernel_open_file_async_close(file);
        if (file->notify_opened)
            kernel_vfs_notify_close(&file->file,(__atomic_load_n(&file->open_flags,__ATOMIC_RELAXED)&3U) ?
                VFS_NOTIFY_CLOSE_WRITE : VFS_NOTIFY_CLOSE_NOWRITE,&file->notify_backing);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        /* The drained description has no reader left to reset. An issued
         * request holds its own cache owner and still needs cancellation. */
        if (file->readahead_cookie)
            kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file),
                file->readahead_cookie);
#endif
        /* At the last reference no new owner can attach resources. For a
         * plain file the recycle check also proves that only the VFS handle
         * and credentials remain. A failed close still retries as usual. */
        if (recycled && !*recycled && file->kind==KERNEL_OPEN_FILE_KIND_REGULAR &&
            !file->vfs_closed && open_file_can_recycle(file)) {
            if (kernel_vfs_close(&file->file))
                return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
            file->vfs_closed=1;
            recycle=true;
            goto DropCredentials;
        }
        release_record_locks(file);
        kernel_flock_release(&file->flock_owner);
        kernel_flock_destroy(&file->flock_identity);
    }
    kernel_block_file_close(file);
    if (file->device_opened) {
        file->device_opened = 0;
        if (file->device->release) file->device->release(file->device_instance);
        file->device_instance = 0;
    }
    if (kernel_open_file_has_epoll_watches(file)) {
        kernel_epoll_notify_file_release(file);
    }
    if (file->generated_ready) kernel_open_file_reset_generated(file);
    if (!file->vfs_closed) {
        if (file->kind == KERNEL_OPEN_FILE_KIND_NAMESPACE || file->kind == KERNEL_OPEN_FILE_KIND_FS_CONTEXT) {
            file->vfs_closed=1;
        } else if (file->kind == KERNEL_OPEN_FILE_KIND_CONSOLE &&
            file->file.private_data == 0) {
            file->vfs_closed = 1U;
        } else if (file->kind == KERNEL_OPEN_FILE_KIND_PATH) {
            if(file->mount_tree){kernel_vfs_close_tree(file->mount_tree);file->mount_tree=NULL;}
            if (kernel_vfs_path_release(&file->file.path)) __builtin_trap();
            file->vfs_closed = 1U;
        } else if (file->kind == KERNEL_OPEN_FILE_KIND_PIPE) {
            if (file->pipe_endpoint_closed == 0U) {
                pipe_status = kernel_pipe_release_endpoint(
                    file->pipe,
                    file->pipe_endpoint);
                if (pipe_status != KERNEL_PIPE_STATUS_OK) {
                    return KERNEL_OPEN_FILE_STATUS_STATE;
                }
                file->pipe_endpoint_closed = 1U;
                file->pipe = 0;
            }
            if (file->file.private_data && kernel_vfs_close(&file->file))
                return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
            file->vfs_closed = 1U;
        }
#if defined(__riscv) || defined(BOAROS_ARCH_LOONGARCH) || defined(BOAROS_ARCH_AARCH64)
        else if (file->kind == KERNEL_OPEN_FILE_KIND_IO_URING) {
            if (kernel_io_uring_release_file(file)) return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
            file->vfs_closed = 1;
        }
#endif
        else if (file->kind==KERNEL_OPEN_FILE_KIND_INOTIFY ||
                   file->kind==KERNEL_OPEN_FILE_KIND_FANOTIFY || file->kind==KERNEL_OPEN_FILE_KIND_BPF ||
                   file->kind==KERNEL_OPEN_FILE_KIND_USERFAULTFD ||
                   file->kind==KERNEL_OPEN_FILE_KIND_SECRETMEM || file->kind==KERNEL_OPEN_FILE_KIND_SECCOMP) {
            file->device->release(file->device_instance);
            file->device_instance=NULL;file->vfs_closed=1;
        } else if(file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
            if(kernel_mqueue_close(file))return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
            file->vfs_closed=1;
        } else if (file->kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
            kernel_pidfd_close(file);file->vfs_closed=1;
        } else if ((file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD || file->kind == KERNEL_OPEN_FILE_KIND_TIMERFD || file->kind == KERNEL_OPEN_FILE_KIND_SIGNALFD)) {
            if (file->kind!=KERNEL_OPEN_FILE_KIND_SIGNALFD) kernel_event_fd_close(file);
            file->vfs_closed=1;
        } else if (file->kind == KERNEL_OPEN_FILE_KIND_EPOLL) {
            if (file->epoll != 0) {
                enum kernel_files_status epoll_status =
                    kernel_epoll_destroy(file->epoll);
                if (epoll_status != KERNEL_FILES_STATUS_OK) {
                    return epoll_status == KERNEL_FILES_STATUS_CLEANUP_REQUIRED
                               ? KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED
                               : KERNEL_OPEN_FILE_STATUS_STATE;
                }
                file->epoll = 0;
            }
            file->vfs_closed = 1U;
        } else if (file->kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
            if (file->socket) kernel_socket_destroy(file->socket);
            file->socket = 0;
            file->vfs_closed = 1U;
        } else if (kernel_vfs_close(&file->file) != 0) {
            return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
        } else {
            file->vfs_closed = 1U;
        }
    }
    if(file->ipc_proc_namespace)kernel_proc_view_release(file->ipc_proc_pid_view);
    kernel_namespace_put(file->ipc_proc_namespace);
    kernel_namespace_put(file->cgroup_namespace);
    kernel_ipc_shm_limits_put(file->proc_shm_limits);
    kernel_namespace_put(file->proc_user_map);
    if (file->proc_page_stream == KERNEL_PROC_PAGE_STREAM_PAGEMAP) {
        kernel_mm_pagemap_put(file->proc_pagemap);
        kernel_heap_release(file->heap, file->proc_pagemap);
    }
    if (file->mapping_path && kernel_vfs_path_release(&file->mapping_path)) __builtin_trap();
    recycle=recycled && !*recycled && file->vfs_closed && open_file_can_recycle(file);
DropCredentials:
    kernel_credentials_put(file->credentials);
    file->credentials = NULL;
    if (recycle)
        *recycled = file;
    else
        kernel_heap_release(file->heap, file);
    *owner = 0;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_release_recycle(
    struct kernel_open_file_description **owner,
    struct kernel_open_file_description **recycled)
{
    if (!owner || !*owner) return KERNEL_OPEN_FILE_STATUS_INVALID_ARGUMENT;
    struct kernel_open_file_description *file=*owner;
    if (!file->heap) return KERNEL_OPEN_FILE_STATUS_STATE;
    uint32_t references=__atomic_load_n(&file->references,__ATOMIC_ACQUIRE);
    int unix_file=file->kind==KERNEL_OPEN_FILE_KIND_SOCKET && kernel_socket_is_unix(file->socket);
    int local=1;
    for (;;) {
        if (references==UINT32_MAX) return KERNEL_OPEN_FILE_STATUS_STATE;
#if BOAROS_MAX_CPUS > 1
        if (references<=1) {
            local=close_is_local(file);
            if (!local) {
                struct kernel_page_cache *cache=kernel_vfs_file_page_cache(&file->file);
                if (cache && kernel_page_cache_needs_cpu0(cache)) {
                    struct close_call call={owner,KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED};
                    return kernel_page_cache_run_cpu0(cache,close_cpu0,&call) ?
                        KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED : call.status;
                }
                struct kernel_task *task=kernel_task_current();
                const struct kernel_mm *bound=NULL;
                int user=kernel_task_has_user_context(task);
                if ((!user && (kernel_cpu_current()->logical_id || (task && !kernel_task_mm_borrow(task,&bound))))
#if !BOAROS_USER_SMP
                    || kernel_cpu_current()->logical_id
#endif
                    ) return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
#if BOAROS_USER_SMP
                if (user && !kernel_scheduler_user_service_active()) {
                    struct kernel_io_context *io=kernel_io_context_current();
                    if (io->locks || io->user_pins || io->cache_writes || kernel_cpu_current()->raw_locks)
                        return KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED;
                    /* Last close unlinks epoll watches under the epoll guard
                     * and drains borrowed callbacks before releasing TCP. */
                    if (file->kind==KERNEL_OPEN_FILE_KIND_SOCKET && !file->async_io &&
                        kernel_socket_is_tcp(file->socket))
                        local=1;
                }
#endif
            }
        }
#endif
        if (!references) break;
        if (__atomic_compare_exchange_n(&file->references,&references,references-1,
            1,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) break;
    }
    if (references>1) {
        *owner=NULL;
        if (unix_file) kernel_socket_rights_changed();
        return KERNEL_OPEN_FILE_STATUS_OK;
    }
    return finish_close(owner,references==1,local,recycled);
}

enum kernel_open_file_status kernel_open_file_release(
    struct kernel_open_file_description **owner)
{
    return kernel_open_file_release_recycle(owner, NULL);
}

static int open_file_live(const struct kernel_open_file_description *file)
{
    return file != 0 && file->heap != 0 && __atomic_load_n(&file->references, __ATOMIC_ACQUIRE) != 0U &&
           !file->vfs_closed;
}

uint32_t kernel_open_file_references(const struct kernel_open_file_description *file)
{ return __atomic_load_n(&file->references,__ATOMIC_ACQUIRE); }

struct kernel_vfs_node *kernel_open_file_node(
    const struct kernel_open_file_description *description)
{
    return description != 0 &&
                   description->kind == KERNEL_OPEN_FILE_KIND_REGULAR
               ? kernel_vfs_file_node(&description->file) : 0;
}

uint64_t kernel_open_file_size(
    const struct kernel_open_file_description *file)
{
    if(open_file_live(file)&&file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE)return 80;
    if (open_file_live(file) && file->block)
        return __atomic_load_n(&file->block->capacity_bytes, __ATOMIC_ACQUIRE);
    if (open_file_live(file) && file->kind == KERNEL_OPEN_FILE_KIND_GENERATED)
        return file->generated_ready ? file->generated_length : 0U;
    return open_file_live(file) ? kernel_vfs_file_size(&file->file) : 0U;
}

int kernel_open_file_control_permission(const struct kernel_open_file_description *file, int write)
{
    if (file->proc_user_map) return 0;
    if (file->proc_shm_limits) {
        uint64_t ignored;
        int result = kernel_ipc_shm_limit_read(file->proc_shm_limits, KERNEL_SHM_LIMIT_MAX, &ignored);
        if (result) return result;
    }
    return kernel_vfs_file_control_permission(&file->file, write);
}

int kernel_open_file_control(const struct kernel_open_file_description *file, int write,
    uint64_t *offset, char *buffer, size_t size, size_t *count)
{
    struct kernel_userns_file user_map = {file->proc_user_map,file->credentials};
    struct kernel_cgroup_control cg={file->cgroup_namespace,
        __atomic_load_n(&file->open_flags,__ATOMIC_RELAXED)};
    void *context=file->proc_user_map?(void *)&user_map:file->proc_shm_limits?
        (void *)file->proc_shm_limits:kernel_vfs_file_control_open_credentials(&file->file)?&cg:NULL;
    return kernel_vfs_file_control(&file->file, context, write, offset, buffer, size, count);
}

int kernel_open_file_generate(struct kernel_open_file_description *file)
{
    if (!open_file_live(file) || file->kind != KERNEL_OPEN_FILE_KIND_GENERATED || file->proc_page_stream)
        return -KERNEL_EINVAL;
    if (file->generated_ready) return 0;
    int result = kernel_vfs_file_snapshot(&file->file,file->heap,file->ipc_proc_namespace,
                                           file->ipc_proc_namespace?file->ipc_proc_pid_view:NULL,
                                           &file->generated_data,
                                           &file->generated_length);
    if (result) {
        if (file->generated_data) kernel_open_file_reset_generated(file);
        return result;
    }
    file->generated_ready = 1U;
    return 0;
}

void kernel_open_file_reset_generated(struct kernel_open_file_description *file)
{
    if (!file || file->kind != KERNEL_OPEN_FILE_KIND_GENERATED) __builtin_trap();
    if (file->proc_page_stream) return;
    if (file->generated_data) kernel_heap_release(file->heap, file->generated_data);
    file->generated_data = 0;
    file->generated_length = 0U;
    file->generated_read_offset = 0;
    file->generated_ready = 0U;
}

uint32_t kernel_open_file_mode(
    const struct kernel_open_file_description *file)
{
    if (!open_file_live(file)) return 0U;
    if(file->kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        struct kernel_vfs_stat stat;
        if(kernel_mqueue_stat((struct kernel_open_file_description *)file,&stat))__builtin_trap();
        return stat.mode;
    }
    if (file->kind == KERNEL_OPEN_FILE_KIND_PIPE && !file->file.private_data) {
        KERNEL_RAW_SCOPE(guard,kernel_pipe_metadata_lock(file->pipe));
        return file->pipe->mode;
    }
    if (file->kind == KERNEL_OPEN_FILE_KIND_PATH)
        return kernel_vfs_path_mode(file->file.path);
    return file->file.mode;
}

uint32_t kernel_open_file_flags(
    const struct kernel_open_file_description *file)
{
    /* 创建/终端取得/fd标志不是OFD状态；F_GETFL结果可直接用于F_SETFL。 */
    const uint32_t open_only = 0100U | 0200U | 0400U | 01000U | 02000000U;
    return open_file_live(file) ? __atomic_load_n(&file->open_flags, __ATOMIC_RELAXED) &
        ~(file->kind==KERNEL_OPEN_FILE_KIND_PIDFD?(open_only&~0200U):open_only) : 0U;
}
int kernel_open_file_noatime_allowed(const struct kernel_open_file_description *file)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    if(kernel_credentials_capable(cred,KERNEL_CAP_FOWNER))return 1;
    if(file->file.private_data)return kernel_vfs_file_noatime_allowed(&file->file);
    struct kernel_vfs_stat stat;
    return !kernel_open_file_pseudo_stat(file,&stat) && stat.uid==cred->fsuid;
}
void kernel_open_file_set_status_flags(struct kernel_open_file_description *file, uint32_t flags)
{
    if (!open_file_live(file)) __builtin_trap();
    /* Regular-file O_ASYNC is published and cleared by the lease owner. */
    const uint32_t mask=00002000U | 00004000U | KERNEL_FILES_O_DIRECT | 01000000U |
        (file->kind == KERNEL_OPEN_FILE_KIND_REGULAR ? 0U : KERNEL_FILES_O_ASYNC);
    uint32_t old=__atomic_load_n(&file->open_flags, __ATOMIC_RELAXED);
    while (!__atomic_compare_exchange_n(&file->open_flags, &old,
        (old & ~mask) | (flags & mask), 1, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {}
}

int kernel_open_file_readable(
    const struct kernel_open_file_description *file)
{
    uint32_t access_mode;

    if (!open_file_live(file)) {
        return 0;
    }
    access_mode = __atomic_load_n(&file->open_flags, __ATOMIC_RELAXED) & 3U;
    switch (file->kind) {
    case KERNEL_OPEN_FILE_KIND_REGULAR:
    case KERNEL_OPEN_FILE_KIND_FS_CONTEXT:
    case KERNEL_OPEN_FILE_KIND_BPF:
    case KERNEL_OPEN_FILE_KIND_INOTIFY:
    case KERNEL_OPEN_FILE_KIND_FANOTIFY:
    case KERNEL_OPEN_FILE_KIND_USERFAULTFD:
    case KERNEL_OPEN_FILE_KIND_IO_URING:
    case KERNEL_OPEN_FILE_KIND_SECRETMEM:
    case KERNEL_OPEN_FILE_KIND_MQUEUE:
    case KERNEL_OPEN_FILE_KIND_BLOCK:
    case KERNEL_OPEN_FILE_KIND_GENERATED:
    case KERNEL_OPEN_FILE_KIND_DIRECTORY:
    case KERNEL_OPEN_FILE_KIND_NULL:
    case KERNEL_OPEN_FILE_KIND_ZERO:
    case KERNEL_OPEN_FILE_KIND_FULL:
    case KERNEL_OPEN_FILE_KIND_RANDOM:
    case KERNEL_OPEN_FILE_KIND_URANDOM:
    case KERNEL_OPEN_FILE_KIND_RTC:
    case KERNEL_OPEN_FILE_KIND_PIPE:
        return access_mode == 0U || access_mode == 2U;
    case KERNEL_OPEN_FILE_KIND_SOCKET:
    case KERNEL_OPEN_FILE_KIND_PIDFD:
    case KERNEL_OPEN_FILE_KIND_SIGNALFD:
    case KERNEL_OPEN_FILE_KIND_TIMERFD:
    case KERNEL_OPEN_FILE_KIND_EVENTFD:
        return 1;
    case KERNEL_OPEN_FILE_KIND_CONSOLE:
        return file->file.private_data == 0 ||
               access_mode == 0U || access_mode == 2U;
    default:
        return 0;
    }
}

int kernel_open_file_writable(
    const struct kernel_open_file_description *file)
{
    if (!open_file_live(file) || file->kind == KERNEL_OPEN_FILE_KIND_PATH) return 0;
    uint32_t access_mode = __atomic_load_n(&file->open_flags, __ATOMIC_RELAXED) & 3U;
    return access_mode == 1U || access_mode == 2U;
}

uint64_t kernel_open_file_offset(
    const struct kernel_open_file_description *file)
{
    return open_file_live(file) ? file->offset : 0U;
}

enum kernel_open_file_status kernel_open_file_seek(
    struct kernel_open_file_description *file,
    uint64_t offset)
{
    if (!open_file_live(file)) {
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    reset_read_prediction(file);
    file->offset = offset;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

enum kernel_open_file_status kernel_open_file_seek_relative(
    struct kernel_open_file_description *file,uint64_t offset)
{
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (open_file_live(file) && file->kind==KERNEL_OPEN_FILE_KIND_REGULAR) {
        uint64_t cookie=0;
        {
            KERNEL_RAW_SCOPE(prediction,&file->offset_lock.lock.metadata);
            cookie=seek_relative_prediction_locked(file,offset);
            file->offset=offset;
        }
        if (cookie) kernel_page_cache_cancel_readahead(kernel_vfs_file_page_cache(&file->file),cookie);
        return KERNEL_OPEN_FILE_STATUS_OK;
    }
#endif
    return kernel_open_file_seek(file,offset);
}

enum kernel_open_file_status kernel_open_file_advance(
    struct kernel_open_file_description *file,
    uint64_t bytes)
{
    if (!open_file_live(file) || bytes > UINT64_MAX - file->offset) {
        return KERNEL_OPEN_FILE_STATUS_STATE;
    }
    file->offset += bytes;
    return KERNEL_OPEN_FILE_STATUS_OK;
}

int kernel_open_file_memory_backed(struct kernel_open_file_description *file)
{ return open_file_live(file) && kernel_vfs_file_memory(&file->file) != 0; }
const struct kernel_vfs_file *kernel_open_file_vfs_borrow(const struct kernel_open_file_description *file)
{ return open_file_live(file) ? &file->file : 0; }
struct kernel_page_cache *kernel_open_file_page_cache(const struct kernel_open_file_description *file)
{ return open_file_live(file) ? kernel_vfs_file_page_cache(&file->file) : 0; }

int kernel_open_file_prepare_memory_page(struct kernel_open_file_description *file,
    uint64_t index, struct kernel_open_file_page_preparation *prepared)
{
    if (!prepared || prepared->pending || !kernel_open_file_memory_backed(file))
        return -KERNEL_EINVAL;
    struct kernel_vfs_node *node = kernel_open_file_node(file);
    KERNEL_LOCK_SCOPE(guard);
    kernel_vfs_node_lock(node, &guard, 0);
    int error = kernel_file_mapping_prepare(node);
    if (error) return error;
    uint64_t epoch;
    if (kernel_file_mapping_epoch(node, &epoch)) return -KERNEL_EBUSY;
    uint64_t size = kernel_open_file_size(file);
    if (index > UINT64_MAX / BOAROS_PAGE_SIZE || index * BOAROS_PAGE_SIZE >= size)
        return -KERNEL_EFAULT;
    uint64_t address;
    int created;
    enum kernel_memory_object_status status = kernel_memory_object_prepare_page(
        kernel_vfs_file_memory(&file->file), index, &address, &created);
    if (status != KERNEL_MEMORY_OBJECT_OK)
        return status == KERNEL_MEMORY_OBJECT_NO_MEMORY ? -KERNEL_ENOMEM :
               status == KERNEL_MEMORY_OBJECT_NO_SPACE ? -KERNEL_ENOSPC : -KERNEL_EIO;
    *prepared = (struct kernel_open_file_page_preparation){
        .address=address, .index=index, .epoch=epoch, .size=size, .pending=1, .created=created};
    return 0;
}

void kernel_open_file_finish_memory_page(struct kernel_open_file_description *file,
    struct kernel_open_file_page_preparation *prepared, int accepted)
{
    if (!prepared || !prepared->pending || !kernel_open_file_memory_backed(file))
        __builtin_trap();
    kernel_memory_object_finish_page(kernel_vfs_file_memory(&file->file),
        prepared->index, prepared->address, accepted);
    prepared->pending = 0;
}

enum kernel_open_file_status kernel_open_file_check_mapping_domain(
    const struct kernel_open_file_description *file,const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    if (!open_file_live(file) || file->kind != KERNEL_OPEN_FILE_KIND_REGULAR)
        return KERNEL_OPEN_FILE_STATUS_STATE;
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    int error=kernel_vfs_check_mapping_domain(node,heap,allocator);
    return error ? KERNEL_OPEN_FILE_STATUS_STATE : KERNEL_OPEN_FILE_STATUS_OK;
}
enum kernel_open_file_status kernel_open_file_check_io_domain(
    const struct kernel_open_file_description *file,const struct kernel_heap *heap,
    const struct physical_page_allocator *allocator)
{
    if (!open_file_live(file) || file->kind!=KERNEL_OPEN_FILE_KIND_REGULAR || file->heap!=heap ||
        kernel_open_file_has_epoll_watches(file) || file->record_locks || file->device_opened || file->generated_ready)
        return KERNEL_OPEN_FILE_STATUS_STATE;
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    int error=kernel_vfs_check_io_domain(node,heap,allocator);
    return error?KERNEL_OPEN_FILE_STATUS_STATE:KERNEL_OPEN_FILE_STATUS_OK;
}
int kernel_open_file_speculative_read_allowed(const struct kernel_open_file_description *file)
{
    return !(__atomic_load_n(&file->read_advice,__ATOMIC_RELAXED)&(KERNEL_READ_RANDOM|KERNEL_READ_NOREUSE));
}

static inline __attribute__((always_inline)) enum kernel_page_cache_status disk_fault_page(
    struct kernel_open_file_description *file,struct kernel_page_cache *cache,
    uint64_t index,uint64_t *address,size_t *valid,int read_window)
{
    uint32_t policy=__atomic_load_n(&file->read_advice,__ATOMIC_RELAXED);
    return kernel_page_cache_get_for_fault(cache,kernel_vfs_data_file(&file->file),index,address,valid,
        policy&(KERNEL_READ_RANDOM|KERNEL_READ_NOREUSE) ? KERNEL_PAGE_CACHE_FAULT_SINGLE : read_window,
        !!(policy&KERNEL_READ_NOREUSE));
}

int kernel_open_file_prepare_mapping_page(struct kernel_open_file_description *file,
    uint64_t index,int read_window,struct kernel_open_file_page_preparation *prepared)
{
    if (kernel_open_file_memory_backed(file)) return kernel_open_file_prepare_memory_page(file,index,prepared);
    if (!prepared || prepared->pending || !open_file_live(file)) return -KERNEL_EINVAL;
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    struct kernel_page_cache *cache=kernel_vfs_file_page_cache(&file->file);
    if (!node || !cache) return -KERNEL_EINVAL;
    /* The MM caller owns its captured inode epoch and validates it again
     * before publishing a PTE. This layer only materializes a cache page and
     * transfers one physical reference; WILLNEED needs no mapping epoch. */
    uint64_t address; size_t valid;
    enum kernel_page_cache_status status=disk_fault_page(file,cache,index,&address,&valid,read_window);
    if (status) return status==KERNEL_PAGE_CACHE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
        status==KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE ? -KERNEL_EFAULT : -KERNEL_EIO;
    *prepared=(struct kernel_open_file_page_preparation){.address=address,.index=index,.pending=1};
    return 0;
}

/* The caller holds a live disk OFD. This path never starts or waits for I/O. */
int kernel_open_file_try_prepare_disk_mapping_page(struct kernel_open_file_description *file,
    uint64_t index, struct kernel_open_file_page_preparation *prepared)
{
    uint32_t policy=__atomic_load_n(&file->read_advice,__ATOMIC_RELAXED);
    uint64_t address;
    size_t valid;
    if (kernel_page_cache_lookup_ready(kernel_vfs_file_page_cache(&file->file),
        kernel_vfs_data_file(&file->file),index,&address,&valid,!!(policy&KERNEL_READ_NOREUSE))) return 0;
    *prepared=(struct kernel_open_file_page_preparation){.address=address,.index=index,.pending=1};
    return 1;
}

void kernel_open_file_finish_mapping_page(struct kernel_open_file_description *file,
    struct kernel_open_file_page_preparation *prepared,int accepted)
{
    if (kernel_open_file_memory_backed(file)) { kernel_open_file_finish_memory_page(file,prepared,accepted); return; }
    if (!prepared || !prepared->pending || !open_file_live(file)) __builtin_trap();
    if (!accepted && physical_page_release(kernel_vfs_file_page_cache(&file->file)->allocator,prepared->address)) __builtin_trap();
    prepared->pending=0;
}

static enum kernel_page_cache_status memory_page(struct kernel_open_file_description *file,
    uint64_t index, uint64_t *address, size_t *valid, int create, int *created)
{
    struct kernel_memory_object *object = kernel_vfs_file_memory(&file->file);
    uint64_t size = kernel_open_file_size(file);
    if (index > UINT64_MAX / BOAROS_PAGE_SIZE || index * BOAROS_PAGE_SIZE >= size)
        return KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE;
    enum kernel_memory_object_status r = create ? kernel_memory_object_get_page(object,index,address,created)
                                              : kernel_memory_object_find_page(object,index,address);
    if (r == KERNEL_MEMORY_OBJECT_OK) {
        uint64_t remaining = size - index * BOAROS_PAGE_SIZE;
        *valid = remaining < BOAROS_PAGE_SIZE ? remaining : BOAROS_PAGE_SIZE;
        return KERNEL_PAGE_CACHE_STATUS_OK;
    }
    return r == KERNEL_MEMORY_OBJECT_NOT_FOUND ? KERNEL_PAGE_CACHE_STATUS_NOT_FOUND :
           r == KERNEL_MEMORY_OBJECT_NO_MEMORY ? KERNEL_PAGE_CACHE_STATUS_NO_MEMORY :
           r == KERNEL_MEMORY_OBJECT_NO_SPACE ? KERNEL_PAGE_CACHE_STATUS_IO : KERNEL_PAGE_CACHE_STATUS_STATE;
}

void kernel_open_file_memory_modified(struct kernel_open_file_description *file)
{
    if (!kernel_open_file_memory_backed(file)) __builtin_trap();
    uintptr_t irq = arch_interrupt_save();
    kernel_tmpfs_memory_modified(&file->file);
    arch_interrupt_restore(irq);
}

enum kernel_page_cache_status kernel_open_file_get_page_for_fault(
    struct kernel_open_file_description *file, uint64_t index,
    uint64_t *address, size_t *valid, int *created,int read_window)
{
    if (!created || !address || !valid || !open_file_live(file) ||
        !file->file.mount || !file->file.mount->private_data)
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    *created = 0;
    if (kernel_open_file_memory_backed(file))
        return memory_page(file, index, address, valid, 1, created);
    return disk_fault_page(file,kernel_vfs_file_page_cache(&file->file),index,address,valid,read_window);
}

void kernel_open_file_discard_new_page(struct kernel_open_file_description *file,
    uint64_t index, uint64_t address)
{
    struct kernel_memory_object *object = kernel_vfs_file_memory(&file->file);
    if (!object) __builtin_trap();
    kernel_memory_object_discard_new_page(object, index, address);
}

enum kernel_page_cache_status kernel_open_file_get_page(
    struct kernel_open_file_description *file,
    uint64_t page_index,
    uint64_t *physical_address,
    size_t *valid_bytes)
{
    if (!open_file_live(file) || file->file.mount == 0 ||
        file->file.mount->private_data == 0) {
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    }
    int created;
    if (kernel_open_file_memory_backed(file)) return memory_page(file,page_index,physical_address,valid_bytes,1,&created);
    return kernel_page_cache_get(
        kernel_vfs_file_page_cache(&file->file),
        kernel_vfs_data_file(&file->file),
        page_index,
        physical_address,
        valid_bytes);
}

enum kernel_page_cache_status kernel_open_file_lookup_page(
    struct kernel_open_file_description *file,
    uint64_t page_index,
    uint64_t *physical_address,
    size_t *valid_bytes)
{
    if (!open_file_live(file) || file->file.mount == 0 ||
        file->file.mount->private_data == 0) {
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    }
    if (kernel_open_file_memory_backed(file)) return memory_page(file,page_index,physical_address,valid_bytes,0,0);
    return kernel_page_cache_lookup(
        kernel_vfs_file_page_cache(&file->file),
        kernel_vfs_data_file(&file->file),
        page_index,
        physical_address,
        valid_bytes);
}

enum kernel_page_cache_status kernel_open_file_alias_attach(
    struct kernel_open_file_description *file, uint64_t page_index,
    uint64_t physical_address, struct kernel_page_cache_alias *alias,
    void *owner, uint64_t virtual_address,
    int (*rearm)(void *owner, uint64_t virtual_address))
{
    if (!open_file_live(file) || file->file.mount == 0 ||
        file->file.mount->private_data == 0)
        return KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT;
    return kernel_page_cache_alias_attach(
        kernel_vfs_file_page_cache(&file->file), &file->file, page_index,
        physical_address, alias, owner, virtual_address, rearm);
}

int kernel_open_file_pread_backing(struct kernel_open_file_description *file,
    struct kernel_vfs_file *backing, uint64_t offset, void *buffer, size_t size,
    uint32_t status_flags, size_t *bytes_read)
{
    if (status_flags&KERNEL_FILES_O_DIRECT)
        return kernel_vfs_direct_pread(backing,offset,buffer,size,bytes_read);
    if (size) kernel_open_file_read_begin(file, offset);
    struct kernel_vfs_read_options options={.no_reuse=kernel_open_file_read_no_reuse(file)};
    int result = kernel_vfs_pread(backing, offset, buffer, size, bytes_read, &options);
    kernel_open_file_read_progress(file, offset, *bytes_read, options.cache_miss);
    return result;
}

int kernel_open_file_pread_mode(struct kernel_open_file_description *file,
    uint64_t offset, void *buffer, size_t size, uint32_t status_flags, size_t *bytes_read)
{
    if (!open_file_live(file)) return -KERNEL_EINVAL;
    size_t ignored;
    if (!bytes_read) bytes_read=&ignored;
    *bytes_read=0;
    if (file->block)
        return kernel_block_file_pread(file,offset,buffer,size,status_flags,bytes_read);
    return kernel_open_file_pread_backing(file,&file->file,offset,buffer,size,status_flags,bytes_read);
}

int kernel_open_file_pread(struct kernel_open_file_description *file,
    uint64_t offset, void *buffer, size_t size, size_t *bytes_read)
{
    return kernel_open_file_pread_mode(file,offset,buffer,size,kernel_open_file_flags(file),bytes_read);
}

int kernel_open_file_sync_range(struct kernel_open_file_description *file,
    uint64_t start, uint64_t end)
{
    if (!open_file_live(file)) return -KERNEL_EBADF;
    struct kernel_io_context *current = kernel_io_context_current();
    if (current->user_pins || current->cache_writes || kernel_cpu_current()->raw_locks)
        return -KERNEL_EIO;
    if (kernel_open_file_io_requires_cpu0(file) && (current->locks ||
        !kernel_scheduler_can_sleep() || arch_external_interrupt_active())) return -KERNEL_EIO;
    return kernel_vfs_sync_range(&file->file, start, end,
                                 &file->observed_writeback_error);
}

int kernel_open_file_poll_requires_cpu0(const struct kernel_open_file_description *file)
{
    return file && ((file->device && !file->device->stateless_io &&
        file->kind!=KERNEL_OPEN_FILE_KIND_INOTIFY) ||
        file->kind==KERNEL_OPEN_FILE_KIND_CONSOLE);
}

uint32_t kernel_open_file_poll(
    struct kernel_open_file_description *file,
    uint32_t requested_events,
    struct kernel_wait_queue **out_queue)
{
    if (file && file->kind == KERNEL_OPEN_FILE_KIND_PATH) {
        if (out_queue) *out_queue = 0;
        return KERNEL_POLLNVAL;
    }

    if (out_queue != 0) {
        *out_queue = 0;
    }
    if (!open_file_live(file)) {
        return KERNEL_POLLNVAL;
    }
    KERNEL_SERVICE_SCOPE_IF(service, kernel_open_file_poll_requires_cpu0(file));
    if (file->device) return file->device->poll ? file->device->poll(file->device_instance, kernel_open_file_flags(file), requested_events, out_queue) :
        KERNEL_POLLIN|KERNEL_POLLOUT|KERNEL_POLLRDNORM|KERNEL_POLLWRNORM;
    switch (file->kind) {
    case KERNEL_OPEN_FILE_KIND_MQUEUE:
        return kernel_mqueue_poll(file,requested_events,out_queue);
    case KERNEL_OPEN_FILE_KIND_PIDFD:
        return kernel_pidfd_poll(file,out_queue);
    case KERNEL_OPEN_FILE_KIND_SIGNALFD:
        return kernel_signal_fd_poll(file,out_queue);
    case KERNEL_OPEN_FILE_KIND_TIMERFD:
    case KERNEL_OPEN_FILE_KIND_EVENTFD:
        return kernel_event_fd_poll(file,requested_events,out_queue);
    case KERNEL_OPEN_FILE_KIND_PIPE:
        return kernel_pipe_poll(file->pipe, file->pipe_endpoint, file->pipe_observed_writers, out_queue);
    case KERNEL_OPEN_FILE_KIND_REGULAR:
    case KERNEL_OPEN_FILE_KIND_BLOCK:
    case KERNEL_OPEN_FILE_KIND_GENERATED:
    case KERNEL_OPEN_FILE_KIND_DIRECTORY:
        return KERNEL_POLLIN | KERNEL_POLLOUT | KERNEL_POLLRDNORM | KERNEL_POLLWRNORM;
    case KERNEL_OPEN_FILE_KIND_EPOLL:
        return kernel_epoll_poll(file->epoll, requested_events, out_queue);
    case KERNEL_OPEN_FILE_KIND_SOCKET:
        return kernel_socket_poll_mask(file->socket,
            requested_events | KERNEL_POLLERR | KERNEL_POLLHUP, out_queue);
    default:
        return KERNEL_POLLNVAL;
    }
}

const struct kernel_credentials *kernel_open_file_credentials(const struct kernel_open_file_description *file)
{
    return file->credentials;
}
