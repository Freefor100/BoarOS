#include <kernel/aio.h>
#include <kernel/io_uring.h>
#include <kernel/io_context.h>
#include <kernel/ioprio.h>
#include "../vfs_notify.h"
#include "private.h"
#include "../open_file_internal.h"
#include "../pipe_internal.h"
#include "../char_device_internal.h"
#include "../block_file_internal.h"
#include "../uaccess_iov_internal.h"
#include "../../mm/uaccess_internal.h"
#include "../vfs_internal.h"
#include "../write_source.h"

#include <kernel/cost.h>
#include <kernel/credentials.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/event_fd.h>
#include <kernel/file_mapping.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/mte.h>
#endif
#include <kernel/mqueue.h>
#include <kernel/signal_fd.h>
#include <kernel/heap.h>
#include <kernel/hugetlb.h>
#include <kernel/irq.h>
#include <kernel/memory_object.h>
#include <kernel/mm.h>
#include <kernel/open_file.h>
#include <kernel/page.h>
#include <kernel/page_cache.h>
#include <kernel/scheduler.h>
#include <kernel/signal.h>
#include <kernel/socket.h>
#include <kernel/socket_control.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include "../vfs_objects.h"
#include <kernel/time.h>
#include <kernel/uts.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <arch/context.h>
#include <arch/mmu.h>
#include <arch/platform_io.h>
#include <arch/uaccess.h>

#define KERNEL_FILES_WRITE_STAGING 64U

/* Scalar access_ok includes empty ranges; uaccess itself intentionally does not.
 * The user limit is a legal empty range, but an address above it is not. */
static int scalar_empty_range_fault(uint64_t address, uint64_t count)
{
    return count == 0U && address != 0U &&
        kernel_user_range_check(address - 1U, 1U) != KERNEL_UACCESS_STATUS_OK;
}

/* 调用现场持OFD pin及MM/files owner；callback结束之前iov与结果地址不退栈。
 * 队列只借用这些owner，不重查fd或再复制数据。 */
struct regular_call {
    const struct kernel_credentials *credentials;
    void (*execute)(void *);
    struct kernel_open_file_description *description;
    const struct kernel_lock_guard *offset_borrow, *operation_borrow;
    struct kernel_vfs_size_limit *size_limit;
    uint64_t length, whence;
    int64_t offset;
    int64_t *result;
    enum kernel_files_status status;
};
static void regular_worker(void *argument)
{
    struct regular_call *call=argument;
    const struct kernel_credentials *previous=kernel_credentials_override(call->credentials);
    call->execute(call);
    (void)kernel_credentials_override(previous);
}
static enum kernel_files_status regular_dispatch(struct regular_call *call,void (*execute)(void *))
{
    call->status=KERNEL_FILES_STATUS_STATE;
    call->credentials=kernel_credentials_current();call->execute=execute;
    struct kernel_page_cache *cache=kernel_open_file_page_cache(call->description);
    const struct kernel_lock_guard *borrow = call->offset_borrow ? call->offset_borrow : call->operation_borrow;
    enum kernel_page_cache_status status = kernel_page_cache_run_cpu0_borrowing(cache,regular_worker,call,borrow);
    return status?KERNEL_FILES_STATUS_STATE:call->status;
}
static int regular_caller_ready(void)
{
    struct kernel_io_context *io=kernel_io_context_current();
    return !io->locks && !io->user_pins && !io->cache_writes && !kernel_cpu_current()->raw_locks &&
        kernel_scheduler_can_sleep() && !arch_external_interrupt_active();
}
static int regular_borrows_offset(struct kernel_open_file_description *description,
    const struct kernel_lock_guard *borrowed)
{
    if (!borrowed) return 0;
    if (borrowed->lock!=&description->offset_lock.lock || !borrowed->write ||
        !borrowed->owner || borrowed->previous) __builtin_trap();
    return 1;
}
static void seek_cpu0(void *);
static void truncate_cpu0(void *);

void kernel_files_size_limit_notify(const struct kernel_vfs_size_limit *limit)
{
    if (!limit->exceeded) return;
    const struct kernel_file_io_actor *actor=kernel_io_context_inline()->file_actor;
    if (actor) {
        (void)kernel_signal_send_file_limit(actor->task);
    } else if (kernel_signal_send_file_limit(kernel_task_current()) != KERNEL_SIGNAL_STATUS_OK) {
        __builtin_trap();
    }
}

/* 核心只报告接纳/断端；仅真实用户调用有SIGPIPE及syscall restart上下文。 */
enum kernel_files_status kernel_files_pipe_result(int64_t bytes,unsigned broken)
{
    if (!broken && bytes != -KERNEL_ERESTARTSYS) return KERNEL_FILES_STATUS_OK;
    struct kernel_task *task=kernel_task_current();
    if (kernel_task_has_user_context(task)) {
        if (broken && kernel_signal_send_task(task,13,0)!=KERNEL_SIGNAL_STATUS_OK)
            return KERNEL_FILES_STATUS_STATE;
        if (bytes==-KERNEL_ERESTARTSYS) kernel_signal_note_syscall_restart(task);
    }
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_release_io(
    struct kernel_files *files,
    struct kernel_open_file_description **owner,
    enum kernel_files_status operation_status)
{
    enum kernel_open_file_status release_status;

    release_status = kernel_open_file_release(owner);
    if (release_status == KERNEL_OPEN_FILE_STATUS_OK) {
        return operation_status;
    }
    if (release_status == KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED &&
        *owner != 0) {
        kernel_files_queue_description(files, *owner);
        *owner = 0;
        return operation_status;
    }
    return KERNEL_FILES_STATUS_STATE;
}

static inline enum kernel_files_status scalar_data_file(struct kernel_files *files,
    int64_t fd, struct kernel_open_file_description **description,
    int64_t *result, bool *borrowed)
{
    *borrowed = false;
    struct kernel_task *task = arch_current_thread_get();
    struct kernel_files_record *record = files->record;
    if (__builtin_expect(task && files == &task->files &&
                         __atomic_load_n(&record->references, __ATOMIC_ACQUIRE) == 1U &&
                         (uint64_t)fd < record->statistics.capacity, 1)) {
        struct kernel_open_file_description *file = record->slots[fd].description;
        if (__builtin_expect(file != NULL, 1)) {
            /* Only the executing owner can mutate its sole table. CLONE_FILES
             * adds an owner and seccomp installs replacements in the target's
             * own syscall before dispatch. Counter and timer operations,
             * like anonymous pipes, keep the slot through a blocking wait. */
            int can_borrow = task->arch.user_mode == 1U &&
                ((file->kind == KERNEL_OPEN_FILE_KIND_PIPE && !file->file.private_data) ||
                 file->kind == KERNEL_OPEN_FILE_KIND_EVENTFD ||
                 file->kind == KERNEL_OPEN_FILE_KIND_TIMERFD ||
                 (file->kind == KERNEL_OPEN_FILE_KIND_REGULAR && !file->block && !file->device) ||
                 (file->device && file->device->stateless_io && file->kind != KERNEL_OPEN_FILE_KIND_PATH));
            if (can_borrow) {
                *description = file;
                *result = 0;
                *borrowed = true;
                return KERNEL_FILES_STATUS_OK;
            }
        }
    }
    return kernel_files_pin_data(files, fd, description, result);
}

static inline enum kernel_files_status scalar_data_done(struct kernel_files *files,
    struct kernel_open_file_description **description, enum kernel_files_status status, bool borrowed)
{
    return borrowed ? status : kernel_files_release_io(files, description, status);
}

/* Sysctl reads commit the backend position only after the complete generated
 * prefix was copied. Every call reads the current configuration. */
static enum kernel_files_status control_read(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    struct kernel_uaccess_iov_cursor *cursor, uint64_t count,
    uint64_t offset, int advance, int64_t *linux_result)
{
    char buffer[KERNEL_UTS_FIELD_SIZE];
    size_t length = 0, copied = 0;
    int result = kernel_open_file_control_permission(description, 0);
    if (!result) result = kernel_open_file_control(description, 0, &offset, buffer,
        count < sizeof(buffer) ? (size_t)count : sizeof(buffer), &length);
    if (!result && length) {
        enum kernel_uaccess_status access = kernel_copy_to_user_iov(
            mm, cursor, buffer, length, &copied);
        if (access == KERNEL_UACCESS_STATUS_FAULT) result = -KERNEL_EFAULT;
        else if (access != KERNEL_UACCESS_STATUS_OK || copied != length)
            return KERNEL_FILES_STATUS_STATE;
    }
    if (result) {
        *linux_result = result;
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    if (advance && kernel_open_file_seek(description, offset) != KERNEL_OPEN_FILE_STATUS_OK)
        return KERNEL_FILES_STATUS_STATE;
    KERNEL_FILES_NOTE(files, bytes_read, length);
    *linux_result = (int64_t)length;
    return KERNEL_FILES_STATUS_OK;
}

/* The backend builds a stable OFD snapshot before any user copy. A fault
 * advances only bytes copied, and seeking to zero starts a new snapshot. */
static enum kernel_files_status mqueue_read_text(struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description *file,const struct kernel_uaccess_iovec *iov,
    size_t iov_count,uint64_t count,uint64_t offset,int advance,int scalar,int64_t *result)
{
    if(!kernel_open_file_readable(file)){*result=-KERNEL_EBADF;return KERNEL_FILES_STATUS_OK;}
    if(scalar&&(kernel_user_range_check(iov[0].base,(size_t)count)||scalar_empty_range_fault(iov[0].base,count))){
        *result=-KERNEL_EFAULT;return KERNEL_FILES_STATUS_OK;
    }
    char buffer[128];size_t n=0,copied=0;
    int error=kernel_mqueue_read(file,offset,buffer,count>sizeof(buffer)?sizeof(buffer):(size_t)count,&n);
    if(error){*result=error;return KERNEL_FILES_STATUS_OK;}
    struct kernel_uaccess_iov_cursor cursor={iov,iov_count,0,0};
    enum kernel_uaccess_status access=kernel_copy_to_user_iov(mm,&cursor,buffer,n,&copied);
    if(advance&&kernel_open_file_advance(file,copied))return KERNEL_FILES_STATUS_STATE;
    *result=copied?(int64_t)copied:access?-KERNEL_EFAULT:0;
    if(access)KERNEL_FILES_NOTE(files,read_failures,1);
    KERNEL_FILES_NOTE(files,bytes_read,copied);return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status proc_page_stream_read(struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description, struct kernel_uaccess_iov_cursor *cursor,
    uint64_t count, uint64_t offset, int advance, int64_t *linux_result)
{
    int pagemap=description->proc_page_stream==KERNEL_PROC_PAGE_STREAM_PAGEMAP;
    struct kernel_mm_pagemap *view=pagemap ? description->proc_pagemap : NULL;
    uint64_t total=0, fault_prefix=0;
    uint64_t consumed;
    int error = 0;
    if (pagemap && !kernel_mm_pagemap_live(view)) goto Out;
    if (offset % sizeof(uint64_t)) { error = -KERNEL_EINVAL; goto Out; }
    int show_pfn=pagemap && kernel_credentials_capable(description->credentials,KERNEL_CAP_SYS_ADMIN);
    uint64_t entries[KERNEL_MM_PAGEMAP_BATCH];
    /* The native proc files implement scalar reads. Vectored IO retains each
     * preceding completed segment when a later one fails alignment or copying. */
    for (size_t i = 0; i < cursor->count && total < count; ++i) {
        uint64_t length = cursor->iov[i].length;
        if (length > count - total) length = count - total;
        if (length % sizeof(uint64_t)) { error = -KERNEL_EINVAL; break; }
        uint64_t done = 0;
        while (done < length) {
            uint64_t remaining = (length - done) / sizeof(uint64_t);
            unsigned batch = remaining > KERNEL_MM_PAGEMAP_BATCH ? KERNEL_MM_PAGEMAP_BATCH : (unsigned)remaining;
            unsigned produced;
            uint64_t first=(offset+total+done)/sizeof(uint64_t);
            if (pagemap)
                error=kernel_mm_pagemap_read(view,first,batch,show_pfn,entries,&produced);
            else
                produced=physical_page_flags_snapshot(description->heap->page_allocator,first,entries,batch);
            if (error || !produced) break;
            size_t bytes = produced * sizeof(uint64_t), copied;
            if (kernel_copy_to_user(mm, cursor->iov[i].base + done, entries, bytes, &copied)) {
                /* kpageflags advances after each successfully copied record,
                 * even when the scalar read returns EFAULT. */
                if (!pagemap) fault_prefix=done+copied/sizeof(uint64_t)*sizeof(uint64_t);
                error = -KERNEL_EFAULT;
                break;
            }
            done += bytes;
        }
        if (error) break;
        total += done;
        if (done != length) break;
    }
Out:
    consumed = total + fault_prefix;
    if (advance && consumed && kernel_open_file_advance(description,consumed))
        return KERNEL_FILES_STATUS_STATE;
    if (error) KERNEL_FILES_NOTE(files, read_failures, 1);
    KERNEL_FILES_NOTE(files, bytes_read, consumed);
    *linux_result = total ? (int64_t)total : error;
    return KERNEL_FILES_STATUS_OK;
}

static inline bool caller_snapshot(const struct kernel_open_file_description *file)
{
    if (file->kind != KERNEL_OPEN_FILE_KIND_GENERATED) return false;
    const struct kernel_vfs_node *node = kernel_vfs_file_node(&file->file);
    return node && node->caller_snapshot;
}

static enum kernel_files_status generated_read(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    struct kernel_uaccess_iov_cursor *cursor, uint64_t count,
    uint64_t offset, int advance, int64_t *linux_result)
{
    if (description->proc_page_stream)
        return proc_page_stream_read(files, mm, description, cursor, count, offset, advance, linux_result);
    if (kernel_vfs_file_is_control(&description->file, 0))
        return control_read(files, mm, description, cursor, count, offset, advance, linux_result);
    if (!count) { *linux_result = 0; return KERNEL_FILES_STATUS_OK; }
    if (description->generated_ready && (!offset || offset != description->generated_read_offset))
        kernel_open_file_reset_generated(description);
    int result = kernel_open_file_generate(description);
    if (result) {
        *linux_result = result;
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    description->generated_read_offset = offset;
    uint64_t total = 0U;
    if (offset < description->generated_length) {
        uint64_t available = description->generated_length - offset;
        if (count > available) count = available;
    } else count = 0U;
    while (total < count) {
        size_t chunk = (size_t)(count - total);
        size_t copied = 0U;
        if (chunk > BOAROS_PAGE_SIZE) chunk = BOAROS_PAGE_SIZE;
        enum kernel_uaccess_status access = kernel_copy_to_user_iov(
            mm, cursor, description->generated_data + offset + total,
            chunk, &copied);
        if (advance && kernel_open_file_advance(description, copied) !=
                           KERNEL_OPEN_FILE_STATUS_OK)
            return KERNEL_FILES_STATUS_STATE;
        total += copied;
        description->generated_read_offset = offset + total;
        KERNEL_FILES_NOTE(files, read_chunks, 1);
        if (access == KERNEL_UACCESS_STATUS_FAULT) {
            *linux_result = total ? (int64_t)total : -KERNEL_EFAULT;
            if (!total) KERNEL_FILES_NOTE(files, read_failures, 1);
            KERNEL_FILES_NOTE(files, bytes_read, total);
            return KERNEL_FILES_STATUS_OK;
        }
        if (access != KERNEL_UACCESS_STATUS_OK || copied != chunk)
            return KERNEL_FILES_STATUS_STATE;
    }
    KERNEL_FILES_NOTE(files, bytes_read, total);
    *linux_result = (int64_t)total;
    return KERNEL_FILES_STATUS_OK;
}

#if defined(__riscv) || defined(__loongarch__)
static enum kernel_uaccess_status memory_read_secret(struct kernel_mm *mm,
    struct kernel_uaccess_iov_cursor *cursor,const void *source,size_t length,size_t *copied)
{
    if (source) return kernel_copy_to_user_iov(mm,cursor,source,length,copied);
    static const unsigned char zero[256];
    *copied = 0;
    while (*copied < length) {
        size_t part = length - *copied;
        if (part > sizeof(zero)) part = sizeof(zero);
        size_t done = 0;
        enum kernel_uaccess_status access = kernel_copy_to_user_iov(mm,cursor,zero,part,&done);
        *copied += done;
        if (access) return access;
    }
    return KERNEL_UACCESS_STATUS_OK;
}
#endif

/* A buffered io_uring retry may report a copied prefix even when the
 * remaining read failed. Publish its shared offset only on success or EOF. */
enum read_position_mode { READ_POSITIONED, READ_ADVANCE, READ_COMMIT_ON_SUCCESS };

#if ARCH_UACCESS_NATIVE
static size_t memory_read_ready(struct kernel_mm *mm, struct kernel_vfs_node *node,
    struct kernel_memory_object *object, uint64_t offset, uint64_t user, size_t length)
{
#if BOAROS_MAX_CPUS > 1
    /* Keep the page-table read side bounded. The next page can require
     * a fault, a COW break, or a writable file-mapping reservation. */
    size_t room=BOAROS_PAGE_SIZE-(offset&BOAROS_PAGE_MASK);
    if (length>room) length=room;
    room=BOAROS_PAGE_SIZE-(user&BOAROS_PAGE_MASK);
    if (length>room) length=room;
    if (length>KERNEL_PAGE_CACHE_WORKER_COPY || kernel_user_range_check(user,length)) return 0;
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active() || user >> 56) return 0;
#endif
#endif
    KERNEL_LOCK_SCOPE(source);
    if (!kernel_vfs_node_try_read(node,&source)) return 0;
    uint64_t size=kernel_vfs_node_size(node);
    if (offset>=size) return 0;
    size_t within=offset&BOAROS_PAGE_MASK;
    if (length>size-offset) length=size-offset;
    if (length>BOAROS_PAGE_SIZE-within) length=BOAROS_PAGE_SIZE-within;
    uint64_t physical;
    KERNEL_LOCK_SCOPE(index);
    if (!kernel_memory_object_try_read_locked(object,offset>>BOAROS_PAGE_SHIFT,&index,&physical))
        return 0;
    void *page;
    if (physical_page_map_owned(mm->allocator,physical,&page)) __builtin_trap();
#if BOAROS_MAX_CPUS > 1
    struct kernel_raw_read_guard mapping __attribute__((cleanup(kernel_raw_read_scope_release)))={0};
    void *to=kernel_mm_borrow_ready_user(mm,user,true,&mapping);
    if (!to) return 0;
    memmove(to,(unsigned char *)page+within,length);
    COST_ADD(USER_RESOLUTIONS,1);
    return length;
#else
    bool copied=memory_file_copy_ready(mm,user,(unsigned char *)page+within,
        physical,length,KERNEL_MM_WRITE);
    return copied ? length : 0;
#endif
}
#endif

static enum kernel_files_status memory_read(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    struct kernel_vfs_node *node, struct kernel_memory_object *object,
    struct kernel_uaccess_iov_cursor *cursor, uint64_t count,
    uint64_t offset, enum read_position_mode advance, int64_t *linux_result)
{
    struct kernel_uaccess_write_cursor output = {0};
    struct kernel_hugetlb_map *huge = kernel_vfs_node_hugetlb(node);
    size_t page_size = huge ? ARCH_MMU_HUGE_SIZE : BOAROS_PAGE_SIZE;
    uint64_t total = 0;
    int error = 0;
    while (total < count) {
        if (offset+total >= kernel_vfs_node_size(node)) break;
        uint64_t destination;
#if ARCH_UACCESS_NATIVE
        /* The general path reuses both page references across fragmented
         * vectors. Do not take an MM read lock for every small fragment. */
        if (object && !output.pin.registration && (BOAROS_MAX_CPUS == 1 || cursor->count==1)) {
            size_t span=kernel_uaccess_iov_contiguous(cursor,count-total,&destination);
            if (!span) __builtin_trap();
            size_t n=memory_read_ready(mm,node,object,offset+total,destination,span);
            if (n) {
                cursor->offset+=n;
                total+=n;
                if (advance==READ_ADVANCE && kernel_open_file_advance(description,n)) __builtin_trap();
                COST_ADD(COPY_TO_USER,n);
                KERNEL_FILES_NOTE(files,read_chunks,1);
                continue;
            }
        }
#endif
        size_t chunk=kernel_uaccess_iov_span(cursor,(size_t)(count-total),&destination);
        if (!chunk) __builtin_trap();
        uint64_t destination_page=destination & ~(uint64_t)BOAROS_PAGE_MASK;
#if defined(__riscv) || defined(__loongarch__)
        int secret_output = 0;
#endif
        if (!output.pin.registration || output.virtual_page!=destination_page) {
            kernel_uaccess_write_cursor_finish(&output);
            enum kernel_uaccess_status status=kernel_uaccess_pin_user_page(mm,destination,KERNEL_MM_WRITE,&output.pin);
            if (status==KERNEL_UACCESS_STATUS_FAULT) {
#if defined(__riscv) || defined(__loongarch__)
                secret_output = kernel_mm_local_secret_address(mm,destination);
                if (!secret_output)
#endif
                { error=-KERNEL_EFAULT;break; }
            } else if (status) __builtin_trap();
            output.virtual_page=destination_page;
        }
        KERNEL_LOCK_SCOPE(source);
        if (!kernel_vfs_node_try_read(node,&source)) {
            /* Truncate can own this inode while draining a destination pin
             * through an mmap alias. Return the pin before waiting for it. */
            kernel_uaccess_write_cursor_finish(&output);
            kernel_vfs_node_lock(node,&source,0);
            continue;
        }
        uint64_t position=offset+total,size=kernel_vfs_node_size(node);
        if (position>=size) break;
        size_t within=position & (page_size-1U);
        size_t available=page_size-within;
        if (available>size-position) available=(size_t)(size-position);
        if (available>count-total) available=(size_t)(count-total);
        uint64_t physical=0;size_t valid=0;
        enum kernel_page_cache_status found;
        if (huge) {
            enum kernel_hugetlb_status status=kernel_hugetlb_file_find_page(huge,
                position/ARCH_MMU_HUGE_SIZE,&physical);
            found=status==KERNEL_HUGETLB_NOT_FOUND ? KERNEL_PAGE_CACHE_STATUS_NOT_FOUND :
                status ? KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT : KERNEL_PAGE_CACHE_STATUS_OK;
            valid=page_size;
        } else {
            enum kernel_memory_object_status status=kernel_memory_object_find_page(object,
                position>>BOAROS_PAGE_SHIFT,&physical);
            found=status==KERNEL_MEMORY_OBJECT_NOT_FOUND ? KERNEL_PAGE_CACHE_STATUS_NOT_FOUND :
                status==KERNEL_MEMORY_OBJECT_NO_MEMORY ? KERNEL_PAGE_CACHE_STATUS_NO_MEMORY :
                status ? KERNEL_PAGE_CACHE_STATUS_STATE : KERNEL_PAGE_CACHE_STATUS_OK;
            valid=page_size;
        }
        void *page=NULL;
        if (!found) {
            if (within>=valid || available>valid-within || physical_page_map_owned(mm->allocator,physical,&page))
                __builtin_trap();
        } else if (found!=KERNEL_PAGE_CACHE_STATUS_NOT_FOUND)
            error=found==KERNEL_PAGE_CACHE_STATUS_NO_MEMORY?-KERNEL_ENOMEM:-KERNEL_EIO;
        size_t copied=0;
#if defined(__riscv) || defined(__loongarch__)
        if (!error && secret_output) {
            /* The physical reference owns the source until copying completes;
             * destination faults must run without the source inode lock. */
            if (available > chunk) available = chunk;
            kernel_lock_release(&source);
            enum kernel_uaccess_status access = memory_read_secret(mm,cursor,
                page ? (unsigned char *)page + within : NULL,available,&copied);
            if (access) error = -KERNEL_EFAULT;
            if (copied) KERNEL_FILES_NOTE(files,read_chunks,1);
        } else
#endif
        {
            while (!error && copied<available) {
                chunk=kernel_uaccess_iov_span(cursor,available-copied,&destination);
                if (!chunk) __builtin_trap();
                /* Both page borrows stay valid across same-page iovec pieces.
                 * End the source qualification before preparing a new user page. */
                if ((destination & ~(uint64_t)BOAROS_PAGE_MASK)!=output.virtual_page) break;
                void *target=(unsigned char *)output.pin.page+(destination&BOAROS_PAGE_MASK);
                if (page) memmove(target,(unsigned char *)page+within+copied,chunk);
                else memset(target,0,chunk);
                COST_ADD(COPY_TO_USER,chunk);
                cursor->offset+=chunk;copied+=chunk;
                KERNEL_FILES_NOTE(files,read_chunks,1);
            }
            kernel_lock_release(&source);
        }
        if (physical && (huge ? physical_page_release_order(mm->allocator,physical,ARCH_MMU_HUGE_ORDER) :
                physical_page_release(mm->allocator,physical))) __builtin_trap();
        if (copied && advance==READ_ADVANCE && kernel_open_file_advance(description,copied) != KERNEL_OPEN_FILE_STATUS_OK)
            __builtin_trap();
        total+=copied;
        if (error) break;
        if (!copied) __builtin_trap();
    }
    kernel_uaccess_write_cursor_finish(&output);
    if (advance==READ_COMMIT_ON_SUCCESS && !error) description->offset=offset+total;
    if (error) KERNEL_FILES_NOTE(files, read_failures, 1);
    KERNEL_FILES_NOTE(files, bytes_read, total);
    *linux_result = total ? (int64_t)total : error;
    return KERNEL_FILES_STATUS_OK;
}

int64_t kernel_files_sync_range_owned(struct kernel_open_file_description *file,
    int64_t offset, int64_t length, unsigned flags)
{
    if (flags & ~KERNEL_SYNC_FILE_RANGE_ALL || offset < 0 || length < 0 ||
        length > INT64_MAX - offset)
        return -KERNEL_EINVAL;
    enum kernel_open_file_kind kind = kernel_open_file_kind(file);
    if (kind == KERNEL_OPEN_FILE_KIND_BLOCK || kind == KERNEL_OPEN_FILE_KIND_MQUEUE)
        return 0;
    if (kind != KERNEL_OPEN_FILE_KIND_REGULAR && kind != KERNEL_OPEN_FILE_KIND_DIRECTORY &&
        kind != KERNEL_OPEN_FILE_KIND_GENERATED)
        return -KERNEL_ESPIPE;
    uint64_t start = (uint64_t)offset & ~(uint64_t)BOAROS_PAGE_MASK;
    uint64_t end = length ? (uint64_t)(offset + length) : (uint64_t)INT64_MAX + 1U;
    end = (end + BOAROS_PAGE_MASK) & ~(uint64_t)BOAROS_PAGE_MASK;
    return kernel_vfs_sync_file_range(&file->file, start, end, flags,
        &file->observed_writeback_error);
}

enum kernel_files_status kernel_files_sync_file_range(struct kernel_files *files,
    int64_t fd, int64_t offset, int64_t length, unsigned flags, int64_t *linux_result)
{
    if (!kernel_files_is_live(files) || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file = NULL;
    enum kernel_files_status status = kernel_files_pin_data(files, fd, &file, linux_result);
    if (status || *linux_result)
        return status;
    pin = (struct kernel_files_pin_guard){files, file};
    *linux_result = kernel_files_sync_range_owned(file, offset, length, flags);
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status sync_pinned(struct kernel_open_file_description *description,
    int datasync,int64_t *linux_result,const struct kernel_lock_guard *borrowed)
{
    if (kernel_open_file_io_requires_cpu0(description) && !borrowed && !regular_caller_ready())
        return KERNEL_FILES_STATUS_STATE;
    enum kernel_open_file_kind kind=kernel_open_file_kind(description);
    *linux_result=kind==KERNEL_OPEN_FILE_KIND_BLOCK ? kernel_block_file_sync(description) :
        kind==KERNEL_OPEN_FILE_KIND_REGULAR || kind==KERNEL_OPEN_FILE_KIND_DIRECTORY ?
        kernel_vfs_sync_borrowing(&description->file,datasync,
            &description->observed_writeback_error,borrowed):-KERNEL_EINVAL;
    return KERNEL_FILES_STATUS_OK;
}
enum kernel_files_status kernel_files_sync(struct kernel_files *files,
    int64_t fd, int datasync, int64_t *linux_result)
{
    struct kernel_open_file_description *description = 0;
    if (!kernel_files_is_live(files) || linux_result == 0)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_pin_data(files, fd, &description,
                                                       linux_result);
    if (status != KERNEL_FILES_STATUS_OK || *linux_result != 0) return status;
    status=sync_pinned(description,datasync,linux_result,NULL);
    return kernel_files_release_io(files,&description,status);
}

enum kernel_files_status kernel_files_syncfs(struct kernel_files *files,
    int64_t fd, int64_t *linux_result)
{
    KERNEL_SERVICE_SCOPE(service);
    struct kernel_open_file_description *description = 0;
    if (!kernel_files_is_live(files) || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_pin_data(files, fd, &description, linux_result);
    if (status != KERNEL_FILES_STATUS_OK || *linux_result) return status;
    if (description->file.mount)
        *linux_result = kernel_vfs_sync_mount(description->file.mount,
                                               &description->observed_mount_error);
    else {
        /* These pseudo-files have no filesystem writeback to wait for. */
        switch (kernel_open_file_kind(description)) {
        case KERNEL_OPEN_FILE_KIND_PIPE:
        case KERNEL_OPEN_FILE_KIND_SOCKET:
        case KERNEL_OPEN_FILE_KIND_EPOLL:
        case KERNEL_OPEN_FILE_KIND_CONSOLE:
        case KERNEL_OPEN_FILE_KIND_EVENTFD:
        case KERNEL_OPEN_FILE_KIND_TIMERFD:
        case KERNEL_OPEN_FILE_KIND_SIGNALFD:
        case KERNEL_OPEN_FILE_KIND_PIDFD:
        case KERNEL_OPEN_FILE_KIND_INOTIFY:
            *linux_result = 0;
            break;
        default:
            *linux_result = -KERNEL_ENOTSUP;
            break;
        }
    }
    return kernel_files_release_io(files, &description, KERNEL_FILES_STATUS_OK);
}

static enum kernel_files_status direct_read(struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description *description,struct kernel_uaccess_iov_cursor *cursor,
    uint64_t request,uint64_t position,int advance,int64_t *result)
{
    size_t align=kernel_vfs_direct_alignment(&description->file);
    if (position>=kernel_open_file_size(description)) { *result=0;return 0; }
    if (!align || position%align || request%align) { *result=-KERNEL_EINVAL;return 0; }
    struct kernel_uaccess_iov_cursor check=*cursor;
    uint64_t left=request;
    while (left) {
        uint64_t address;size_t n=kernel_uaccess_iov_span(&check,left,&address);
        if (!n || address%align || n%align) { *result=-KERNEL_EINVAL;return 0; }
        check.offset+=n;left-=n;
    }
    struct kernel_task_io_buffer staging={0};
    if (kernel_task_io_buffer_acquire(&staging,mm->allocator)) { *result=-KERNEL_ENOMEM;return 0; }
    uint64_t total=0;int error=0;
    while (total<request) {
        size_t n=request-total,done=0,copied=0;
        if (n>BOAROS_PAGE_SIZE) n=BOAROS_PAGE_SIZE;
        error=kernel_vfs_direct_pread(&description->file,position+total,staging.data,n,&done);
        enum kernel_uaccess_status access=KERNEL_UACCESS_STATUS_OK;
        if (done) access=kernel_copy_to_user_iov(mm,cursor,staging.data,done,&copied);
        total+=copied;
        if (advance && copied && kernel_open_file_advance(description,copied)) __builtin_trap();
        KERNEL_FILES_NOTE(files,read_chunks,1);
        if (access) { error=-KERNEL_EFAULT;break; }
        if (error || done<n) break;
    }
    kernel_task_io_buffer_release(&staging);
    KERNEL_FILES_NOTE(files,bytes_read,total);
    *result=total?(int64_t)total:error;
    return 0;
}

#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
static unsigned copy_cached_pages(struct kernel_mm *mm, struct kernel_uaccess_iov_cursor *cursor,
    const struct kernel_page_cache_read_page *pages, size_t count, uint64_t bytes, int *miss)
{
    uint64_t address;
    size_t available=kernel_uaccess_iov_contiguous(cursor,bytes,&address);
    if (available<2U*BOAROS_PAGE_SIZE) return 0;
#if defined(__riscv) || BOAROS_MAX_CPUS > 1
    if (address&BOAROS_PAGE_MASK) return 0;
#endif
    if (count>available/BOAROS_PAGE_SIZE) count=available/BOAROS_PAGE_SIZE;
    unsigned done=0;
    while (count-done>1) {
        unsigned window=count-done;
        if (window>KERNEL_MM_COPY_READY_PAGES) window=KERNEL_MM_COPY_READY_PAGES;
#if defined(__loongarch__) && BOAROS_MAX_CPUS == 1
        struct kernel_mm_copy_source_page source[KERNEL_MM_COPY_READY_PAGES];
        unsigned prepared=0;
        while (prepared<window) {
            const struct kernel_page_cache_read_page *page=&pages[done+prepared];
            if (page->status || page->valid_bytes!=BOAROS_PAGE_SIZE) break;
            source[prepared]=(struct kernel_mm_copy_source_page){
                kernel_page_cache_read_data(page), page->physical_address};
            prepared++;
        }
#else
        const void *source[KERNEL_MM_COPY_READY_PAGES];
        unsigned prepared=kernel_page_cache_read_data_prefix(pages+done,source,window);
#endif
        if (prepared<2) break;
#if defined(__loongarch__) && BOAROS_MAX_CPUS == 1
        unsigned copied=kernel_mm_copy_cache_to_ready_user_pages(mm,address,source,prepared);
#elif BOAROS_MAX_CPUS > 1
        unsigned copied=kernel_mm_copy_to_ready_user_run(mm,address,source,prepared) ?
            prepared : 0;
#else
        unsigned copied=kernel_mm_copy_to_ready_user_pages(mm,address,source,prepared);
        if (!copied && !done)
            copied=kernel_mm_copy_to_missing_anon_pages(mm,address,source,prepared);
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        for (unsigned i=0;i<copied && !*miss;i++) *miss=pages[done+i].cache_miss;
#else
        (void)miss;
#endif
        done+=copied;
        address+=(uint64_t)copied*BOAROS_PAGE_SIZE;
        if (copied<window) break;
    }
    cursor->offset+=(uint64_t)done*BOAROS_PAGE_SIZE;
    return done;
}
#endif

#if ARCH_UACCESS_NATIVE && BOAROS_MAX_CPUS > 1
/* The source and a shared writable mapping can name the same page through
 * different virtual addresses. Compare and copy through the kernel mapping
 * while the writable pin owns both permission and dirty accounting. */
static __attribute__((noinline)) bool copy_mapped_read_page(struct kernel_mm *mm,
    uint64_t address, const unsigned char *source, size_t length)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (aarch64_mte_storage_active()) return false;
#endif
    struct kernel_mm_user_pin pin = {0};
    if (kernel_user_range_check(address, length) ||
        kernel_uaccess_pin_user_page(mm, address, KERNEL_MM_WRITE, &pin)) return false;
    memmove((unsigned char *)pin.page + (address & BOAROS_PAGE_MASK), source, length);
    kernel_mm_unpin_user_page(&pin);
    COST_ADD(COPY_TO_USER, length);
    return true;
}
#endif

/* 缓存批次只覆盖剩余需求；复制前已经结束存储锁，整个批次的成功页都有独立引用。 */
static enum kernel_files_status disk_read(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    const struct kernel_vfs_file *backing, uint32_t flags,
    struct kernel_uaccess_iov_cursor *cursor, uint64_t request,
    uint64_t position, enum read_position_mode advance, int64_t *linux_result
    )
{
    if (flags&KERNEL_FILES_O_DIRECT)
        return direct_read(files,mm,description,cursor,request,position,advance,linux_result);
    struct kernel_page_cache *cache=kernel_vfs_file_page_cache(backing);
    struct kernel_vfs_node *node=kernel_vfs_file_node(backing);
    uint64_t total = 0;
    int error = 0, done = 0;
    enum kernel_files_status status = KERNEL_FILES_STATUS_OK;
    size_t chunks=0;
    int no_reuse=kernel_open_file_read_no_reuse(description);
    uint64_t read_start = position;
    int cache_miss = 0;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
    bool positioned_ahead = !advance && backing == &description->file &&
        kernel_open_file_positioned_read_ahead(description,position,request);
#if defined(__loongarch__) || BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP
    bool positioned_stream = !advance && backing == &description->file && node && node->detached_read;
#else
    const bool positioned_stream = false;
#endif
    enum kernel_page_cache_fault_window narrow_window=backing==&description->file ?
        kernel_open_file_read_narrow_window(description,position,request,positioned_stream) :
        KERNEL_PAGE_CACHE_FAULT_SINGLE;
#if BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES > 4
    struct kernel_task *reader = advance ? kernel_task_current() : NULL;
#endif
#endif
    while (total < request && !done) {
        /* As in kernel_vfs_pread, this snapshot only sizes the demand. The
         * cache still revalidates every requested page against live EOF. */
        uint64_t end=kernel_vfs_node_size(node);
        if (position>=end) break;
        uint64_t remaining=request-total;
        if (remaining>end-position) remaining=end-position;
        size_t start = position & BOAROS_PAGE_MASK;
        size_t count = (start + remaining + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
        if (count > KERNEL_PAGE_CACHE_READ_BATCH_MAX) count = KERNEL_PAGE_CACHE_READ_BATCH_MAX;
        struct kernel_page_cache_read_page pages[KERNEL_PAGE_CACHE_READ_BATCH_MAX];
        enum kernel_page_cache_status loaded;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        bool forward_ahead = positioned_ahead;
        /* A short initial read can be the start of a buffered stream.
         * Small files can share that first transfer with the rest of the
         * file, within the existing cache admission rules. */
        enum kernel_page_cache_fault_window initial = KERNEL_PAGE_CACHE_FAULT_SINGLE;
        bool starts_small_file=advance && remaining<=1024U;
#if defined(__loongarch__)
        bool starts_aligned_scan = remaining == 4096U ||
            (BOAROS_USER_SMP && remaining >= 1024U && remaining < 4096U && !(remaining & (remaining - 1U)));
#else
        bool starts_aligned_scan = BOAROS_PAGE_SIZE == 4096U &&
            (remaining == BOAROS_PAGE_SIZE ||
             (BOAROS_USER_SMP && remaining >= 1024U && remaining < BOAROS_PAGE_SIZE && !(remaining & (remaining - 1U))));
#endif
        if ((starts_small_file || starts_aligned_scan) && !position && end>BOAROS_PAGE_SIZE &&
            !no_reuse && backing==&description->file &&
            cache && kernel_open_file_speculative_read_allowed(description) &&
            physical_page_total(cache->allocator)>(128U*1024U*1024U)/BOAROS_PAGE_SIZE) {
            if (starts_aligned_scan || end<=4U*BOAROS_PAGE_SIZE) initial=KERNEL_PAGE_CACHE_READ_INITIAL_AHEAD;
#if BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES > 4
            if (reader && end<=KERNEL_PAGE_CACHE_INITIAL_READ_MAX*BOAROS_PAGE_SIZE &&
                reader->initial_read_confidence>=3)
                initial=KERNEL_PAGE_CACHE_READ_INITIAL_TRAINED_AHEAD;
#endif
        }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES && BOAROS_PAGE_SIZE > 4096
        forward_ahead |= advance && count==1 && backing==&description->file &&
            kernel_open_file_read_forward_window(description,position);
#endif
#if BOAROS_USER_SMP || BOAROS_PAGE_SHIFT == 12
        if (count==1 && !narrow_window && !forward_ahead && !initial &&
            ((!advance && remaining>=BOAROS_PAGE_SIZE/4U) ||
             (BOAROS_USER_SMP && position && end>=KERNEL_PAGE_CACHE_STREAM_BASE_PAGES*BOAROS_PAGE_SIZE)) &&
            backing==&description->file && !no_reuse &&
            kernel_open_file_speculative_read_allowed(description))
            narrow_window=KERNEL_PAGE_CACHE_READ_CONTEXT_AHEAD;
#endif
#if BOAROS_PAGE_CACHE_WIDE_READ
        unsigned stream = 0;
        if (count > 1 && (positioned_stream ||
                (BOAROS_MAX_CPUS == 1 && backing == &description->file)))
            stream = kernel_open_file_read_wide_window(description, position, remaining);
#if BOAROS_USER_SMP || BOAROS_PAGE_SHIFT == 12
        /* Start a bounded window on the first large read of the file.
         * Adjacent demand can consume it while the predictor trains. */
        if (!stream && positioned_stream && count > 1 && !position &&
            remaining >= BOAROS_PAGE_CACHE_READAHEAD_PAGES * BOAROS_PAGE_SIZE &&
            kernel_open_file_speculative_read_allowed(description))
            stream = KERNEL_OPEN_FILE_WIDE_STREAM_START;
#endif
#endif
#if BOAROS_USER_SMP
        if (count==1 && narrow_window==KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND)
            loaded=kernel_page_cache_get_demand_page(cache,backing,
                position>>BOAROS_PAGE_SHIFT,pages,kernel_open_file_read_demand_pages(description));
        else
#endif
        if (count==1 && (narrow_window || forward_ahead || initial))
            loaded=kernel_page_cache_get_forward_page(cache,backing,
                position>>BOAROS_PAGE_SHIFT,pages,narrow_window ? narrow_window :
                initial ? initial : KERNEL_PAGE_CACHE_FAULT_READ_AHEAD);
        else
#if BOAROS_PAGE_CACHE_WIDE_READ
        if (stream)
            loaded = kernel_page_cache_get_stream_batch(cache, backing,
                position >> BOAROS_PAGE_SHIFT, pages, count,
                positioned_stream &&
                (BOAROS_MAX_CPUS == 1 || stream == KERNEL_OPEN_FILE_WIDE_STREAM_TRAINED));
        else
#endif
#endif
        loaded = kernel_page_cache_get_batch(
            cache, backing,
            position >> BOAROS_PAGE_SHIFT, pages, count, no_reuse);
        if (loaded == KERNEL_PAGE_CACHE_STATUS_INVALID_ARGUMENT) {
            status=KERNEL_FILES_STATUS_STATE;
            break;
        }
#if BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES > 4
        if (reader && initial && !pages[0].status && pages[0].cache_miss &&
            reader->initial_read_confidence)
            reader->initial_read_confidence--;
#endif
        struct kernel_uaccess_write_cursor user_copy={0};
        unsigned ready=0;
#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
        if (!start && count>1) {
            do {
                unsigned copied=copy_cached_pages(mm,cursor,pages+ready,count-ready,
                    remaining-(size_t)ready*BOAROS_PAGE_SIZE,&cache_miss);
                if (!copied) break;
                ready+=copied;
            } while (ready+1<count && cursor->count>1);
            size_t copied=(size_t)ready*BOAROS_PAGE_SIZE;
            total+=copied;
            position+=copied;
            chunks+=ready;
            if (advance==READ_ADVANCE) description->offset=position;
        }
#endif
        for (size_t i = ready; i < count; i++) {
            struct kernel_page_cache_read_page *part = &pages[i];
            chunks++;
            if (part->status == KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE ||
                (!part->status && start >= part->valid_bytes)) { done = 1; break; }
            if (part->status) {
                error = part->status == KERNEL_PAGE_CACHE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
                done = 1; break;
            }
            const unsigned char *page;
            size_t chunk, copied = 0, last = i;
#if ARCH_UACCESS_NATIVE
            /* Adjacent cache hits can share the same user copy while the
             * batch owns all of them. The copy still reports a fault prefix. */
            if (cursor->count == 1 && i + 1 < count) {
                size_t used;
                page=kernel_page_cache_read_span(part,count-i,start,request-total,&chunk,&used);
                last=i+used-1;
                part=&pages[last];
            } else
#endif
            {
                page=kernel_page_cache_read_data(part);
                chunk=part->valid_bytes-start;
                if (chunk>request-total) chunk=request-total;
            }
            enum kernel_uaccess_status access;
            if (cursor->count==1) {
                uint64_t address=cursor->iov->base+cursor->offset;
#if ARCH_UACCESS_NATIVE && BOAROS_MAX_CPUS > 1
                size_t dest = address & BOAROS_PAGE_MASK;
                if (__builtin_expect(dest > start && dest - start < chunk &&
                        chunk <= BOAROS_PAGE_SIZE - dest && kernel_file_mapping_has_mappings(node), 0) &&
                    copy_mapped_read_page(mm, address, page+start, chunk)) {
                    copied = chunk;
                    access = KERNEL_UACCESS_STATUS_OK;
                } else access=kernel_copy_to_user(mm,address,page+start,chunk,&copied);
#else
                /* A single source span has no later page to reuse a retained pin. */
                access=count==1 || last!=i ? kernel_copy_to_user(mm,address,page+start,chunk,&copied) :
                    kernel_uaccess_write_cursor_copy(mm,&user_copy,address,page+start,chunk,&copied);
#endif
                cursor->offset+=copied;
            } else {
                access=kernel_copy_to_user_iov_cursor(mm,cursor,&user_copy,page+start,chunk,&copied);
            }
            /* A later user page can fault and the task may be reaped while
             * blocked. Keep the copied prefix visible to other FD owners. */
            if (copied > chunk) {
                status = KERNEL_FILES_STATUS_STATE; done = 1; break;
            }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            if (copied && part->cache_miss) cache_miss=1;
#endif
            if (last!=i) {
                chunks+=copied==chunk?last-i:(start+copied)/BOAROS_PAGE_SIZE;
                i=last;
            }
            total += copied; position += copied;
            /* The open-file owner and its offset qualification cover this
             * call. Position is already bounded by the file and page end. */
            if (advance==READ_ADVANCE) description->offset = position;
            if (access == KERNEL_UACCESS_STATUS_FAULT) {
                error = -KERNEL_EFAULT; done = 1; break;
            }
            if (access || copied != chunk) {
                status = KERNEL_FILES_STATUS_STATE; done = 1; break;
            }
            if (part->valid_bytes < BOAROS_PAGE_SIZE) { done = 1; break; }
            start = 0;
        }
        /* 包括错误或user fault之后未消费的成功页；不能靠下一次请求归还。 */
#if ARCH_UACCESS_NATIVE && BOAROS_MAX_CPUS > 1
        if (cursor->count!=1) kernel_uaccess_write_cursor_finish(&user_copy);
#else
        kernel_uaccess_write_cursor_finish(&user_copy);
#endif
        kernel_page_cache_put_batch(cache, pages, count);
    }
#if BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES > 4
    /* Repeated short headers followed by substantial sequential reads justify
     * merging larger initial reads. Every cold initial window spends credit. */
    if (reader && read_start && read_start<=1024U && total>=BOAROS_PAGE_SIZE &&
        !no_reuse && backing==&description->file &&
        kernel_open_file_speculative_read_allowed(description) && reader->initial_read_confidence<6)
        reader->initial_read_confidence+=2;
#endif
#if (defined(__loongarch__) || BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP) && BOAROS_PAGE_CACHE_READAHEAD_PAGES
    if (positioned_stream)
        kernel_open_file_positioned_read_progress(description,read_start,(size_t)total,cache_miss);
    else
#endif
        kernel_open_file_read_progress(description,read_start,(size_t)total,cache_miss);
    if (advance==READ_COMMIT_ON_SUCCESS && !error && !status) description->offset=position;
    if (chunks) KERNEL_FILES_NOTE(files,read_chunks,chunks);
    if (error) KERNEL_FILES_NOTE(files, read_failures, 1);
    KERNEL_FILES_NOTE(files, bytes_read, total);
    *linux_result = total ? (int64_t)total : error;
    return status;
}

#if BOAROS_USER_SMP && ARCH_UACCESS_NATIVE && !BOAROS_COST_DIAGNOSTICS
#define SCALAR_READ_MULTIPAGE 1
enum { SCALAR_CACHED_READ_MAX = KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES };
#else
#define SCALAR_READ_MULTIPAGE 0
enum { SCALAR_CACHED_READ_MAX = BOAROS_MAX_CPUS > 1 ? 4096U : 1024U };
#endif

static int cache_read_eligible(struct kernel_open_file_description *file,
    const struct kernel_uaccess_iov_cursor *cursor,uint64_t request,uint32_t flags)
{
    enum { fallback_cached_max = BOAROS_MAX_CPUS > 1 ? 4096U : 1024U };
    return request<=fallback_cached_max && cursor->count==1 && !cursor->index &&
        request<=cursor->iov->length-cursor->offset && !(flags&KERNEL_FILES_O_DIRECT) &&
        !kernel_open_file_read_no_reuse(file);
}

static size_t read_cached_user(const struct kernel_vfs_file *backing,struct kernel_mm *mm,
    const struct kernel_uaccess_iov_cursor *cursor,uint64_t position,size_t request,bool *complete)
{
    return kernel_page_cache_try_read_user(backing,position,mm,
        cursor->iov->base+cursor->offset,request,complete);
}

#if BOAROS_MAX_CPUS == 1
static size_t read_cached_offset(struct kernel_mm *mm,struct kernel_open_file_description *file,
    const struct kernel_uaccess_iov_cursor *cursor,uint64_t request,bool vector)
{
    uint32_t flags=kernel_open_file_flags(file);
    if (!cache_read_eligible(file,cursor,request,flags)) return 0;
    size_t copied;
    {
        KERNEL_IRQ_SCOPE(irq);
        if (kernel_rwlock_busy_locked(&file->offset_lock.lock,1)) return 0;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        if (file->read_sequential || file->readahead_cookie) return 0;
#endif
        /* The installed description and the two ready mappings remain live
         * through the bounded copy and the shared-position update. */
        if (vector) {
            /* A plain readv checks the entire range at this offset. Use
             * the ready mapping copy so a miss leaves no partial prefix. */
            if (file->offset>INT64_MAX-request) return 0;
            copied=kernel_page_cache_try_read_worker(kernel_vfs_data_file(&file->file),
                file->offset,mm,cursor->iov->base,request);
        } else {
            copied=read_cached_user(kernel_vfs_data_file(&file->file),mm,cursor,file->offset,request,NULL);
        }
        file->offset+=copied;
    }
    if (copied) kernel_vfs_file_accessed(&file->file,flags);
    return copied;
}
#endif

static enum kernel_files_status read_disk_file(
    struct kernel_files *files, struct kernel_mm *mm, struct kernel_open_file_description *file,
    const struct kernel_vfs_file *backing, uint32_t flags,
    struct kernel_uaccess_iov_cursor *cursor, uint64_t request, uint64_t position, int advance,
    int64_t *result)
{
    if (cache_read_eligible(file,cursor,request,flags)) {
        size_t copied;
        bool complete=true;
        {
#if BOAROS_MAX_CPUS == 1
            KERNEL_IRQ_SCOPE(irq);
#endif
            copied=read_cached_user(backing,mm,cursor,position,request,&complete);
        }
        if (copied) {
            cursor->offset+=copied;
            if (advance) file->offset=position+copied;
            KERNEL_FILES_NOTE(files,read_chunks,1);
            KERNEL_FILES_NOTE(files,bytes_read,copied);
            if (!complete) {
                int64_t tail=0;
                enum kernel_files_status status=disk_read(files,mm,file,backing,flags,cursor,request-copied,
                    position+copied,advance,&tail);
                *result=(int64_t)copied+(tail>0?tail:0);
                return status;
            }
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
            if (!advance && backing==&file->file)
                (void)kernel_open_file_positioned_read_ahead(file,position,request);
#endif
#if (BOAROS_MAX_CPUS == 1 || BOAROS_USER_SMP) && BOAROS_PAGE_CACHE_READAHEAD_PAGES
            const struct kernel_vfs_node *node=kernel_vfs_file_node(backing);
            if (!advance && backing==&file->file && node && node->detached_read)
                kernel_open_file_positioned_read_progress(file,position,copied,0);
            else
#endif
                kernel_open_file_read_progress(file,position,copied,0);
            *result=(int64_t)copied;
            return KERNEL_FILES_STATUS_OK;
        }
    }
    return disk_read(files,mm,file,backing,flags,cursor,request,position,advance,result);
}

static enum kernel_files_status read_device_zeros(
    struct kernel_files *files,struct kernel_mm *mm,struct kernel_uaccess_iov_cursor *cursor,
    uint64_t count,int64_t *linux_result)
{
    static const unsigned char zeros[BOAROS_PAGE_SIZE];
    struct kernel_uaccess_write_cursor destination={0};
    size_t remaining=count>KERNEL_FILES_MAX_RW_COUNT ? KERNEL_FILES_MAX_RW_COUNT : (size_t)count;
    size_t total=0;
    enum kernel_uaccess_status access=KERNEL_UACCESS_STATUS_OK;
    if (remaining && remaining<=sizeof(zeros) && cursor->count==1 &&
        cursor->index==0 && cursor->offset==0 && cursor->iov[0].length>=remaining) {
        access=kernel_copy_to_user(mm,cursor->iov[0].base,zeros,remaining,&total);
        KERNEL_FILES_NOTE(files,read_chunks,1);
        goto finish;
    }
    while (remaining) {
        size_t copied;
        size_t size=remaining<sizeof(zeros) ? remaining : sizeof(zeros);
        access=kernel_copy_to_user_iov_cursor(mm,cursor,&destination,zeros,size,&copied);
        total+=copied;
        KERNEL_FILES_NOTE(files,read_chunks,1);
        if (access) break;
        remaining-=size;
    }
    kernel_uaccess_write_cursor_finish(&destination);
finish:
    if (access && access!=KERNEL_UACCESS_STATUS_FAULT) return KERNEL_FILES_STATUS_STATE;
    *linux_result=total || !access ? (int64_t)total : -KERNEL_EFAULT;
    if (*linux_result<0) KERNEL_FILES_NOTE(files,read_failures,1);
    else KERNEL_FILES_NOTE(files,bytes_read,total);
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_mm_status copy_nowait_read(struct kernel_mm *mm,uint64_t address,
    const void *source,size_t size,uint64_t source_page)
{
#if BOAROS_MAX_CPUS == 1
    if (size<=4096U) {
        KERNEL_IRQ_SCOPE(irq);
        void *destination=kernel_mm_ready_cache_address(mm,address,KERNEL_MM_WRITE,source_page);
        if (destination) {
            memmove(destination,source,size);
            return KERNEL_MM_STATUS_OK;
        }
    }
#if BOAROS_PAGE_SIZE > 4096
    else {
        /* The vector cursor bounds this span to one destination page.
         * Keep its mapping stable without masking interrupts for the copy. */
        kernel_preempt_disable();
        void *destination;
        {
            KERNEL_IRQ_SCOPE(irq);
            destination=kernel_mm_ready_cache_address(mm,address,KERNEL_MM_WRITE,source_page);
        }
        if (destination) memmove(destination,source,size);
        kernel_preempt_enable();
        if (destination) return KERNEL_MM_STATUS_OK;
    }
#endif
#else
    (void)source_page;
#endif
    struct kernel_mm_user_pin pin={0};
    enum kernel_mm_status status=kernel_mm_try_pin_ready_user_write(mm,address,&pin);
    if (!status) {
        memmove((unsigned char *)pin.page+(address&BOAROS_PAGE_MASK),source,size);
        kernel_mm_unpin_user_page(&pin);
    }
    return status;
}

#if BOAROS_MAX_CPUS > 1
/* A single resident file page may straddle two user pages. The inline
 * attempt must not consume a prefix if the worker will have to retry.
 * Neither pin can fault, block, or borrow a writable cache alias. */
static __attribute__((noinline)) enum kernel_mm_status copy_ready_pair(struct kernel_mm *mm,
    uint64_t address, const unsigned char *source, size_t first, size_t length)
{
    struct kernel_mm_user_pin pins[2]={0};
    if (kernel_mm_try_pin_ready_user_write(mm,address,&pins[0]))
        return KERNEL_MM_STATUS_CONFLICT;
    if (kernel_mm_try_pin_ready_user_write(mm,address+first,&pins[1])) {
        kernel_mm_unpin_user_page(&pins[0]);
        return KERNEL_MM_STATUS_CONFLICT;
    }
    memmove((unsigned char *)pins[0].page+(address&BOAROS_PAGE_MASK),source,first);
    memmove(pins[1].page,source+first,length-first);
    kernel_mm_unpin_user_pair(pins);
    return KERNEL_MM_STATUS_OK;
}
#endif

static int64_t read_ready_file(struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *file, struct kernel_uaccess_iov_cursor *cursor,
    uint64_t request, uint64_t position, bool advance, bool nowait)
{
    struct kernel_vfs_node *node = kernel_open_file_node(file);
    struct kernel_page_cache *cache = kernel_vfs_file_page_cache(&file->file);
    int no_reuse = kernel_open_file_read_no_reuse(file);
    uint64_t total = 0;
    int error = 0;

    while (!error && total < request && position < kernel_vfs_node_size(node)) {
        uint64_t physical;
        size_t valid;
        const void *page;
        size_t offset = position & BOAROS_PAGE_MASK;
        enum kernel_page_cache_status status = kernel_page_cache_lookup_nowait(cache,
            &file->file,position,&physical,&valid,no_reuse,nowait ? request-total : 0,&page);
        if (status == KERNEL_PAGE_CACHE_STATUS_OUT_OF_RANGE) break;
        if (status) {
            error = -KERNEL_EAGAIN;
            break;
        }
        if (offset < valid) {
            size_t remaining = valid - offset;
            if (remaining > request - total) remaining = request - total;
            const unsigned char *source = (const unsigned char *)page + offset;
            KERNEL_FILES_NOTE(files, read_chunks, 1);
            while (remaining) {
                uint64_t address;
                size_t chunk = kernel_uaccess_iov_span(cursor, remaining, &address);
                if (!chunk) __builtin_trap();
                enum kernel_mm_status pinned;
#if BOAROS_MAX_CPUS > 1
                if (!nowait && chunk<remaining) {
                    pinned=copy_ready_pair(mm,address,source,chunk,remaining);
                    chunk=remaining;
                } else
#endif
                    pinned=copy_nowait_read(mm,address,source,chunk,physical);
                if (pinned) {
                    error = pinned == KERNEL_MM_STATUS_NOT_MAPPED ||
                        pinned == KERNEL_MM_STATUS_ACCESS ? -KERNEL_EFAULT : -KERNEL_EAGAIN;
                    break;
                }
                cursor->offset += chunk;
                position += chunk;
                total += chunk;
                source += chunk;
                remaining -= chunk;
                if (advance) file->offset = position;
            }
        }
        if (physical_page_release(cache->allocator, physical)) __builtin_trap();
        if (offset >= valid || valid < BOAROS_PAGE_SIZE) break;
    }
    if (!total && error) KERNEL_FILES_NOTE(files, read_failures, 1);
    if (total) kernel_vfs_file_accessed_nowait(&file->file, kernel_open_file_flags(file));
    KERNEL_FILES_NOTE(files, bytes_read, total);
    return total ? (int64_t)total : error;
}

#if BOAROS_MAX_CPUS == 1
static bool read_cached_eof(struct kernel_open_file_description *file)
{
    struct kernel_vfs_node *node=file->file.private_data;
    if (!node || __atomic_load_n(&file->offset,__ATOMIC_RELAXED)<kernel_vfs_node_size(node) ||
        node->hugetlb || node->instance->ops->data_file || file->proc_page_stream ||
        (!node->memory && !node->instance->page_cache)) return false;
    uint32_t flags;
    {
        /* The offset and size must describe the same instant. EOF leaves
         * the position unchanged, so no offset lock is needed afterwards. */
        KERNEL_IRQ_SCOPE(irq);
        flags=kernel_open_file_flags(file);
        if ((flags&KERNEL_FILES_O_DIRECT) || kernel_rwlock_busy_locked(&file->offset_lock.lock,1) ||
            file->offset<kernel_vfs_node_size(node)) return false;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
        if (file->read_sequential || file->readahead_cookie) return false;
#endif
        if (!node->memory)
            return (flags&KERNEL_FILES_O_NOATIME) || !kernel_vfs_file_atime_enabled(&file->file);
    }
    /* The memory file may need write admission to update its access time. */
    kernel_vfs_file_accessed(&file->file,flags);
    return true;
}
#endif

#if BOAROS_MAX_CPUS == 1 && (defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64))
static bool read_resident_length(uint64_t length)
{
#if defined(__loongarch__)
    /* Common buffered reads are smaller than LoongArch's 16 KiB base page. */
    if (length>SCALAR_CACHED_READ_MAX && length<=4096U) return true;
#endif
    return length>=BOAROS_PAGE_SIZE && length<=KERNEL_MM_COPY_READY_PAGES*BOAROS_PAGE_SIZE &&
        !(length&BOAROS_PAGE_MASK);
}

/* The caller owns the file position and has already checked the user range.
 * This copy can finish without taking page references or faulting. */
static size_t read_resident_pages(const struct kernel_vfs_file *file,struct kernel_mm *mm,
    uint64_t position,const struct kernel_uaccess_iovec *iov,size_t length)
{
#if defined(__riscv)
    return kernel_page_cache_try_read_pages_user(file,position,mm,iov->base,length);
#else
#if defined(__loongarch__)
    if (length>=BOAROS_PAGE_SIZE)
        return kernel_page_cache_try_read_pages_user(file,position,mm,iov->base,length);
#endif
    return kernel_page_cache_try_read_iov_user(file,position,mm,iov,1,length,0) ? length : 0;
#endif
}
#endif

enum read_route { READ_NORMAL, READ_AFTER_MISS, READ_RETRY_TAIL };

static enum kernel_files_status read_file_data(struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description, struct kernel_uaccess_iov_cursor *cursor,
    uint64_t count, int scalar, int64_t *linux_result, enum kernel_open_file_kind kind,
    const struct kernel_lock_guard *borrowed_offset, enum read_route route)
{
    bool tried_resident=route!=READ_NORMAL;
    enum read_position_mode advance=route==READ_RETRY_TAIL ? READ_COMMIT_ON_SUCCESS : READ_ADVANCE;
    if (scalar && (kernel_user_range_check(cursor->iov[0].base,count) ||
        scalar_empty_range_fault(cursor->iov[0].base,count))) {
        KERNEL_FILES_NOTE(files,read_failures,1);
        *linux_result=-KERNEL_EFAULT;
        return KERNEL_FILES_STATUS_OK;
    }
    if (scalar && description->file.notify_access_perm) {
        *linux_result = kernel_vfs_fanotify_permission(&description->file, VFS_NOTIFY_ACCESS_PERM, NULL);
        if (*linux_result) return KERNEL_FILES_STATUS_OK;
    }
    if (count == 0U && !description->proc_page_stream) {
        *linux_result = 0;
        return KERNEL_FILES_STATUS_OK;
    }
#if BOAROS_MAX_CPUS == 1
    if (scalar && kind==KERNEL_OPEN_FILE_KIND_REGULAR && !borrowed_offset && read_cached_eof(description)) {
        *linux_result=0;
        return KERNEL_FILES_STATUS_OK;
    }
    if (!tried_resident && scalar && count<=1024 && kind==KERNEL_OPEN_FILE_KIND_REGULAR && !borrowed_offset &&
        !kernel_open_file_memory_backed(description) &&
        !kernel_vfs_node_hugetlb(kernel_open_file_node(description))) {
        size_t copied=read_cached_offset(mm,description,cursor,count,false);
        if (copied) {
            cursor->offset+=copied;
            KERNEL_FILES_NOTE(files,read_chunks,1);
            KERNEL_FILES_NOTE(files,bytes_read,copied);
            *linux_result=(int64_t)copied;
            return KERNEL_FILES_STATUS_OK;
        }
    }
#endif
    KERNEL_LOCK_SCOPE(offset_guard);
    if ((kind == KERNEL_OPEN_FILE_KIND_REGULAR || kind == KERNEL_OPEN_FILE_KIND_GENERATED) &&
        !regular_borrows_offset(description,borrowed_offset))
        kernel_mutex_lock(&description->offset_lock, &offset_guard);
    uint64_t position = kernel_open_file_offset(description);
    uint64_t request = count > KERNEL_FILES_MAX_RW_COUNT ? KERNEL_FILES_MAX_RW_COUNT : count;
    if (kind == KERNEL_OPEN_FILE_KIND_GENERATED)
        return generated_read(files, mm, description, cursor, request, position, 1, linux_result);
    uint32_t flags=kernel_open_file_flags(description);
    if (kind == KERNEL_OPEN_FILE_KIND_REGULAR) {
        kernel_open_file_read_begin(description, position);
        kernel_vfs_file_accessed(&description->file,flags);
    }
    const struct kernel_vfs_file *backing=kernel_vfs_data_file(&description->file);
    struct kernel_vfs_node *node=kernel_vfs_file_node(backing);
    if (node && (node->memory || node->hugetlb))
        return memory_read(files,mm,description,node,node->memory,cursor,request,position,advance,linux_result);
#if BOAROS_MAX_CPUS == 1 && BOAROS_PAGE_CACHE_READAHEAD_PAGES && \
    (defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64))
    /* A tracked stream still has to publish readahead progress. Reuse the
     * position qualification to copy ready pages before acquiring borrows. */
    if (scalar && description->read_sequential && read_resident_length(count) &&
        (count<BOAROS_PAGE_SIZE || !(position&BOAROS_PAGE_MASK)) &&
#if defined(__riscv)
        !(cursor->iov->base&BOAROS_PAGE_MASK) &&
#endif
        !(flags&KERNEL_FILES_O_DIRECT) && !kernel_open_file_read_no_reuse(description)) {
        kernel_preempt_disable();
        size_t copied=read_resident_pages(backing,mm,position,cursor->iov,count);
        kernel_preempt_enable();
        if (copied) {
            description->offset=position+copied;
            kernel_open_file_read_progress(description,position,copied,0);
            KERNEL_FILES_NOTE(files,read_chunks,
                ((position&BOAROS_PAGE_MASK)+copied+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT);
            KERNEL_FILES_NOTE(files,bytes_read,copied);
            *linux_result=(int64_t)copied;
            return KERNEL_FILES_STATUS_OK;
        }
    }
#endif
    if (tried_resident || request>SCALAR_CACHED_READ_MAX)
        return disk_read(files,mm,description,backing,flags,cursor,request,position,advance,linux_result);
    return read_disk_file(files, mm, description, backing, flags, cursor, request, position, 1, linux_result);
}

static enum kernel_files_status read_socket_pinned(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **description_owner, struct kernel_socket *socket,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count, int scalar,
    int64_t *linux_result, uint32_t socket_flags, struct kernel_socket_address *peer,
    uint32_t *message_size, struct kernel_socket_message *socket_message)
{
    /* Snapshot blocking mode once while the description is pinned. */
    if (!(socket_flags & KERNEL_SOCKET_MSG_DONTWAIT) &&
        (kernel_open_file_flags(*description_owner) & KERNEL_FILES_O_NONBLOCK))
        socket_flags |= KERNEL_SOCKET_MSG_DONTWAIT;
    uint64_t target = 0;
    int timeout_captured = 0;
    if (scalar && kernel_user_range_check(iov[0].base,count)) {
        *linux_result=-KERNEL_EFAULT;
        KERNEL_FILES_NOTE(files,read_failures,1);
        return KERNEL_FILES_STATUS_OK;
    }
    int message = (socket_flags & KERNEL_SOCKET_IO_MESSAGE) != 0;
    /* read(0)可直接返回；recv(0)仍须检查协议状态和等待条件。 */
    int discard = (socket_flags & KERNEL_SOCKET_MSG_TRUNC) &&
        kernel_socket_discard_receive(socket, socket_flags);
    if (count == 0U && !message) {
        *linux_result = 0;
        return KERNEL_FILES_STATUS_OK;
    }
    if (iov_count == 1U && iov[0].length >= count && !discard &&
        !(socket_flags & KERNEL_SOCKET_MSG_PEEK) && !socket_message) {
        uint32_t capacity = count > (uint64_t)__INT_MAX__ ? (uint32_t)__INT_MAX__ : (uint32_t)count;
        int64_t fast_result = 0;
        if (kernel_socket_try_recv_dgram(socket, mm, iov[0].base, capacity,
                socket_flags, peer, message_size, &target, &timeout_captured, &fast_result)) {
            *linux_result = fast_result;
            if (fast_result < 0) KERNEL_FILES_NOTE(files, read_failures, 1);
            else {
                KERNEL_FILES_NOTE(files, read_chunks, 1);
                KERNEL_FILES_NOTE(files, bytes_read, (uint64_t)fast_result);
            }
            return KERNEL_FILES_STATUS_OK;
        }
    }
    struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0U, 0U};
    uint64_t total = 0U;
    if ((socket_flags & KERNEL_SOCKET_MSG_PEEK) && !socket_message) __builtin_trap();
    /* Unlike TCP, Linux UNIX stream peeks stop at the available prefix. */
    int unix_waitall = (socket_flags & KERNEL_SOCKET_MSG_WAITALL) &&
        !(socket_flags & KERNEL_SOCKET_MSG_PEEK) && kernel_socket_is_unix_stream(socket);
    struct kernel_socket_read_request read_request = {
        .waitall = (socket_flags & KERNEL_SOCKET_MSG_WAITALL) &&
            (unix_waitall || kernel_socket_is_tcp(socket)),
        .unix_waitall = unix_waitall,
    };
    int received = 0;
    if (read_request.waitall && !(socket_flags & KERNEL_SOCKET_MSG_DONTWAIT)) {
        uint64_t timeout = kernel_socket_receive_timeout(socket);
        if (timeout) {
            uint64_t now = kernel_time_monotonic_ns();
            target = UINT64_MAX - now < timeout ? UINT64_MAX : now + timeout;
        }
        timeout_captured = 1;
    }
    while (total < count || (message && total == 0)) {
        uint64_t remaining = count - total;
        received = kernel_socket_reserve_read(
            socket, kernel_task_current(),
            &read_request, description_owner,
            remaining > UINT32_MAX ? UINT32_MAX : (uint32_t)remaining,
            socket_flags & KERNEL_SOCKET_MSG_DONTWAIT, socket_message);
        if (received == -KERNEL_EAGAIN && (total == 0U || read_request.waitall) && !(socket_flags & KERNEL_SOCKET_MSG_DONTWAIT)) {
            /* ready后数据仍可能被另一reader取走，本次调用只取得一次预算。 */
            if (!timeout_captured) {
                uint64_t timeout = kernel_socket_receive_timeout(socket);
                if (timeout) {
                    uint64_t now = kernel_time_monotonic_ns();
                    target = UINT64_MAX - now < timeout ? UINT64_MAX : now + timeout;
                }
                timeout_captured = 1;
            }
            int waited = target && kernel_time_monotonic_ns() >= target ? -KERNEL_EAGAIN :
                kernel_socket_wait_read(socket, &read_request, target, socket_flags);
            if (waited == 0) continue;
            /* An interrupted continuation returns its payload without
             * publishing ancillary data, matching Linux UNIX streams. */
            if (unix_waitall && waited == -KERNEL_EINTR && total)
                socket_message->receive_state = KERNEL_SOCKET_RECEIVE_STREAM_INTERRUPTED;
            received = waited;
        }
        if (received < 0 || read_request.socket == 0) break;
        int datagram = read_request.datagram;
        if (datagram || (peer && !total && kernel_socket_is_unix(socket)))
            kernel_socket_read_info(&read_request, peer, datagram ? message_size : 0);
        int fault = !discard && kernel_socket_read_user(&read_request, mm, &cursor);
        KERNEL_FILES_NOTE(files, read_chunks, 1);
        total += kernel_socket_finish_read(&read_request, fault);
        if (fault) { received = -KERNEL_EFAULT; break; }
        /* Ordinary reads stop at the ready prefix. WAITALL releases the
         * reservation and receive credit before waiting for more data. */
        if (!read_request.waitall || !received || read_request.unix_control_boundary) break;
    }
    *linux_result = total != 0U ? (int64_t)total : received;
    if (*linux_result < 0) KERNEL_FILES_NOTE(files, read_failures, 1);
    else KERNEL_FILES_NOTE(files, bytes_read, total);
    return KERNEL_FILES_STATUS_OK;
}

static inline __attribute__((always_inline)) enum kernel_files_status read_pipe(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description, const struct kernel_uaccess_iovec *iov,
    size_t iov_count, uint64_t count, uint32_t flags, int64_t *result)
{
    if (kernel_pipe_readv(description->pipe,mm,iov,iov_count,count,flags,result) ||
        (*result == -KERNEL_ERESTARTSYS && kernel_files_pipe_result(*result,0)))
        return KERNEL_FILES_STATUS_STATE;
    if (*result > 0 && description->file.private_data)
        kernel_vfs_file_accessed(&description->file,flags);
    if (*result < 0) KERNEL_FILES_NOTE(files,read_failures,1);
    else KERNEL_FILES_NOTE(files,bytes_read,(uint64_t)*result);
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status read_pinned(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_open_file_description **description_owner,
    const struct kernel_uaccess_iovec *iov,
    size_t iov_count,
    uint64_t count, int scalar,
    int64_t *linux_result, uint32_t socket_flags,
    struct kernel_socket_address *peer, uint32_t *message_size, struct kernel_socket_message *socket_message, const struct kernel_lock_guard *borrowed_offset)
{
    struct kernel_open_file_description *description = *description_owner;
    if (description->block) {
        if (scalar && kernel_open_file_readable(description) &&
            (kernel_user_range_check(iov[0].base,count) || scalar_empty_range_fault(iov[0].base,count))) {
            *linux_result=-KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files,read_failures,1);
            return KERNEL_FILES_STATUS_OK;
        }
        enum kernel_files_status status = kernel_block_file_io(description, mm, iov, iov_count,
            count, 0, 0, 0, linux_result);
        if (!status) {
            if (*linux_result < 0) KERNEL_FILES_NOTE(files, read_failures, 1);
            else KERNEL_FILES_NOTE(files, bytes_read, (uint64_t)*linux_result);
        }
        return status;
    }
    const enum kernel_open_file_kind kind = kernel_open_file_kind(description);
    if (kind == KERNEL_OPEN_FILE_KIND_PIPE)
        return read_pipe(files,mm,description,iov,iov_count,count,
            __atomic_load_n(&description->open_flags,__ATOMIC_RELAXED),linux_result);
    if (kind == KERNEL_OPEN_FILE_KIND_SOCKET)
        return read_socket_pinned(files, mm, description_owner, description->socket, iov,
            iov_count, count, scalar, linux_result, socket_flags, peer, message_size, socket_message);
    if (kind == KERNEL_OPEN_FILE_KIND_SECRETMEM || kind == KERNEL_OPEN_FILE_KIND_IO_URING) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_REGULAR && !description->device) {
        if (!kernel_open_file_readable(description)) {
            *linux_result = -KERNEL_EBADF;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return KERNEL_FILES_STATUS_OK;
        }
        struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0U, 0U};
        return read_file_data(files, mm, description, &cursor, count, scalar, linux_result,
            kind, borrowed_offset, READ_NORMAL);
    }
    if(kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        KERNEL_LOCK_SCOPE(guard);kernel_mutex_lock(&description->offset_lock,&guard);
        return mqueue_read_text(files,mm,description,iov,iov_count,count,
            kernel_open_file_offset(description),1,scalar,linux_result);
    }
    if(kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
        *linux_result=-KERNEL_EINVAL;return KERNEL_FILES_STATUS_OK;
    }
    if (kind==KERNEL_OPEN_FILE_KIND_NAMESPACE) {
        *linux_result=(kernel_open_file_flags(description)&010000000U)?-KERNEL_EBADF:-KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind==KERNEL_OPEN_FILE_KIND_SIGNALFD) {
        *linux_result=kernel_signal_fd_read(description,mm,iov,iov_count,count);
        if (*linux_result<0) KERNEL_FILES_NOTE(files,read_failures,1);
        else KERNEL_FILES_NOTE(files,bytes_read,(uint64_t)*linux_result);
        return KERNEL_FILES_STATUS_OK;
    }
    if ((kind==KERNEL_OPEN_FILE_KIND_EVENTFD || kind==KERNEL_OPEN_FILE_KIND_TIMERFD)) {
        *linux_result=kernel_event_fd_io(description,mm,iov,iov_count,count,0);
        if (*linux_result<0) KERNEL_FILES_NOTE(files,read_failures,1);
        else KERNEL_FILES_NOTE(files,bytes_read,(uint64_t)*linux_result);
        return KERNEL_FILES_STATUS_OK;
    }
    KERNEL_SERVICE_SCOPE_IF(service, !description->proc_page_stream && !caller_snapshot(description) &&
        !(description->device && description->device->stateless_io) && kind != KERNEL_OPEN_FILE_KIND_INOTIFY &&
        kind != KERNEL_OPEN_FILE_KIND_REGULAR);
    uint64_t total = 0U;
    struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0U, 0U};

    if (kind == KERNEL_OPEN_FILE_KIND_EPOLL) {
        *linux_result = -KERNEL_EINVAL;
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    if (!kernel_open_file_readable(description)) {
        *linux_result = -KERNEL_EBADF;
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    if (description->device) {
        const struct kernel_char_device *device = description->device;
        if (scalar && device->empty_range_fault && iov_count == 1U && count == 0U &&
            iov[0].base != 0U &&
            kernel_user_range_check(iov[0].base - 1U, 1U) !=
                KERNEL_UACCESS_STATUS_OK) {
            *linux_result = -KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return KERNEL_FILES_STATUS_OK;
        }
        if (scalar && kernel_user_range_check(iov[0].base,count)) {
            *linux_result=-KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files,read_failures,1);
            return KERNEL_FILES_STATUS_OK;
        }
        if (device->zero_fill) return read_device_zeros(files,mm,&cursor,count,linux_result);
        if (device->readv) {
            enum kernel_files_status status = device->readv(description->device_instance,
                kernel_task_current(), files, description_owner, 0, mm, iov, iov_count,
                count > KERNEL_FILES_MAX_RW_COUNT ? KERNEL_FILES_MAX_RW_COUNT : count,
                kernel_open_file_flags(description), linux_result);
            if (*linux_result < 0) KERNEL_FILES_NOTE(files, read_failures, 1);
            else KERNEL_FILES_NOTE(files, bytes_read, (uint64_t)*linux_result);
            return status;
        }
        unsigned char staging[64];
        uint64_t request = count > KERNEL_FILES_MAX_RW_COUNT
                      ? KERNEL_FILES_MAX_RW_COUNT : count;
        while (total < request || (device->read_once && !total)) {
            if (device->interruptible_bulk && total >= 256U &&
                kernel_signal_has_pending(kernel_task_current())) break;
            size_t received = 0U;
            size_t copied = 0U;
            size_t chunk = request - total < sizeof(staging)
                               ? (size_t)(request - total) : sizeof(staging);
            int result = device->read(description->device_instance, kernel_task_current(), kernel_open_file_flags(description), staging,
                                      chunk, &received);
            if (result) {
                *linux_result = total ? (int64_t)total : result;
                if (!total) KERNEL_FILES_NOTE(files, read_failures, 1);
                KERNEL_FILES_NOTE(files, bytes_read, total);
                return KERNEL_FILES_STATUS_OK;
            }
            if (received > chunk) return KERNEL_FILES_STATUS_STATE;
            if (!received) break;
            enum kernel_uaccess_status access = kernel_copy_to_user_iov(
                mm, &cursor, staging, received, &copied);
            total += copied;
            KERNEL_FILES_NOTE(files, read_chunks, 1);
            if (access == KERNEL_UACCESS_STATUS_FAULT) {
                *linux_result = total ? (int64_t)total : -KERNEL_EFAULT;
                KERNEL_FILES_NOTE(files, bytes_read, total);
                if (total == 0U) KERNEL_FILES_NOTE(files, read_failures, 1);
                return KERNEL_FILES_STATUS_OK;
            }
            if (access != KERNEL_UACCESS_STATUS_OK || copied != received)
                return KERNEL_FILES_STATUS_STATE;
            if (device->read_once || received < chunk) break;
        }
        KERNEL_FILES_NOTE(files, bytes_read, total);
        *linux_result = (int64_t)total;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_DIRECTORY) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        *linux_result = -KERNEL_EISDIR;
        return KERNEL_FILES_STATUS_OK;
    }
    return read_file_data(files, mm, description, &cursor, count, scalar, linux_result,
        kind, borrowed_offset, READ_NORMAL);
}

enum kernel_files_status kernel_files_read(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t *linux_result)
{
    user_buffer = kernel_user_buffer_address(user_buffer);
    struct kernel_uaccess_iovec iov = {user_buffer, count};
    struct kernel_open_file_description *description = 0;
    enum kernel_files_status status;
    bool borrowed;
    bool tried_resident = false;

    if (__builtin_expect((((uint64_t)(!kernel_files_is_live(files)) |
                           (uint64_t)(mm == 0) |
                           (uint64_t)(linux_result == 0)) != 0U), 0)) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_FILES_NOTE(files, read_calls, 1);
    status = scalar_data_file(files, fd, &description, linux_result, &borrowed);
    if (__builtin_expect(status != KERNEL_FILES_STATUS_OK, 0)) return status;
    if (__builtin_expect(*linux_result != 0, 0)) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    if (description->device && description->device->zero_fill) {
        if (!kernel_open_file_readable(description)) *linux_result = -KERNEL_EBADF;
        else if (kernel_user_range_check(user_buffer,count) ||
                 (description->device->empty_range_fault && scalar_empty_range_fault(user_buffer,count)))
            *linux_result = -KERNEL_EFAULT;
        else {
            struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
            status=read_device_zeros(files,mm,&cursor,count,linux_result);
            if (!status && *linux_result>0)
                kernel_vfs_notify_file(&description->file,VFS_NOTIFY_ACCESS);
            return scalar_data_done(files,&description,status,borrowed);
        }
        KERNEL_FILES_NOTE(files,read_failures,1);
        return scalar_data_done(files,&description,KERNEL_FILES_STATUS_OK,borrowed);
    }
    if (description->kind == KERNEL_OPEN_FILE_KIND_PIPE) {
        uint32_t flags = __atomic_load_n(&description->open_flags,__ATOMIC_RELAXED);
        if (flags & 1U) {
            *linux_result = -KERNEL_EBADF;
            KERNEL_FILES_NOTE(files,read_failures,1);
        } else if (kernel_user_range_check(user_buffer,count)) {
            *linux_result = -KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files,read_failures,1);
        } else {
            status = read_pipe(files,mm,description,&iov,1U,count,flags,linux_result);
        }
        if (!status && *linux_result > 0 && description->file.private_data)
            kernel_vfs_notify_file(&description->file,VFS_NOTIFY_ACCESS);
        return scalar_data_done(files,&description,status,borrowed);
    }
    if (description->kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
        status = read_socket_pinned(files, mm, &description, description->socket, &iov, 1U, count,
            1, linux_result, 0, NULL, NULL, NULL);
        return scalar_data_done(files, &description, status, borrowed);
    }
#if BOAROS_MAX_CPUS == 1 || ARCH_UACCESS_NATIVE || defined(__loongarch__)
    uint64_t fast_skip = (uint64_t)(count - 1U >= SCALAR_CACHED_READ_MAX) |
                         (uint64_t)(description->kind != KERNEL_OPEN_FILE_KIND_REGULAR) |
                         (uint64_t)(description->block != NULL) |
                         (uint64_t)(description->device != NULL);
    if (__builtin_expect(fast_skip == 0U, 1)) {
        uint32_t open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        if (__builtin_expect((open_flags & 1U) != 0U, 0)) {
            *linux_result = -KERNEL_EBADF;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(user_buffer > ARCH_MMU_USER_LIMIT - count, 0) &&
            kernel_user_range_check(user_buffer, count)) {
            *linux_result = -KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        uint64_t opt_skip = (uint64_t)(description->file.notify_access_perm != 0) |
                            (uint64_t)((open_flags & KERNEL_FILES_O_DIRECT) != 0U) |
                            (uint64_t)(kernel_open_file_read_no_reuse(description) != 0);
        if (__builtin_expect(opt_skip == 0U, 1)) {
            size_t copied = 0;
            bool complete = true;
            uint64_t read_pos = 0;
#if SCALAR_READ_MULTIPAGE
            KERNEL_LOCK_SCOPE(partial_position);
#endif
            {
#if BOAROS_MAX_CPUS > 1
                KERNEL_RAW_SCOPE(position, &description->offset_lock.lock.metadata);
                uint64_t lock_skip = (uint64_t)(kernel_rwlock_busy_locked(&description->offset_lock.lock, 1) != 0);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                bool seq_hit = false;
                if (!lock_skip && (description->read_sequential != 0U || description->readahead_cookie != 0U)) {
                    uint64_t cur_off = description->offset;
                    uint64_t end_off = cur_off + count;
                    uint64_t next_unread = (end_off >> BOAROS_PAGE_SHIFT) + !!(end_off & BOAROS_PAGE_MASK);
                    unsigned lead = description->readahead_pages >> 1;
                    if (!lead) lead = 1U;
                    bool tail = BOAROS_USER_SMP && (description->read_sequential & READ_TAIL_COVERED) &&
                        next_unread <= description->readahead_end;
                    if (!(description->read_sequential & (READ_FORWARD_SEEK | READ_WIDE)) &&
                        cur_off == __atomic_load_n(&description->read_end, __ATOMIC_RELAXED) &&
                        (tail || (description->readahead_end > next_unread &&
                            description->readahead_end - next_unread > lead))) {
                        seq_hit = true;
                    } else {
                        lock_skip = 1U;
                    }
                }
#endif
                if (__builtin_expect(lock_skip == 0U, 1)) {
                    read_pos = description->offset;
                    copied = kernel_page_cache_try_read_user(kernel_vfs_data_file(&description->file),
                        read_pos, mm, user_buffer, (size_t)count, &complete);
                    description->offset += copied;
#if SCALAR_READ_MULTIPAGE
                    /* Keep the same open description's offset exclusive across a
                     * user page fault. Only the tail needs a sleeping lock. */
                    if (copied && !complete)
                        kernel_mutex_lock_metadata(&description->offset_lock, &partial_position, &position);
#endif
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                    if (seq_hit && copied && complete)
                        __atomic_store_n(&description->read_end, description->offset, __ATOMIC_RELAXED);
#endif
                    tried_resident = true;
                }
#else
                KERNEL_IRQ_SCOPE(irq);
                uint64_t lock_skip = (uint64_t)(kernel_rwlock_busy_locked(&description->offset_lock.lock, 1) != 0)
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                                   | (uint64_t)(description->read_sequential != 0U)
                                   | description->readahead_cookie
#endif
                                   ;
                if (__builtin_expect(lock_skip == 0U, 1)) {
                    read_pos = description->offset;
                    copied = kernel_page_cache_try_read_user(kernel_vfs_data_file(&description->file),
                        read_pos, mm, user_buffer, (size_t)count, &complete);
                    description->offset += copied;
                    tried_resident = true;
                }
#endif
            }
#if SCALAR_READ_MULTIPAGE
            if (__builtin_expect(copied != 0U && complete, 1)) {
#else
            if (__builtin_expect(copied != 0U, 1)) {
#endif
                kernel_vfs_file_accessed(&description->file,
                    open_flags & ~(0100U | 0200U | 0400U | 01000U | 02000000U));
                KERNEL_FILES_NOTE(files, read_chunks,
                    ((read_pos & BOAROS_PAGE_MASK) + copied + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
                KERNEL_FILES_NOTE(files, bytes_read, copied);
                *linux_result = (int64_t)copied;
                kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
                return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
            }
#if SCALAR_READ_MULTIPAGE
            if (__builtin_expect(copied != 0U, 0)) {
                KERNEL_FILES_NOTE(files, read_chunks,
                    ((read_pos & BOAROS_PAGE_MASK) + copied + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
                KERNEL_FILES_NOTE(files, bytes_read, copied);
                struct kernel_uaccess_iovec tail_iov = {user_buffer + copied, count - copied};
                struct kernel_uaccess_iov_cursor tail_cursor = {&tail_iov, 1U, 0U, 0U};
                int64_t tail = 0;
                status = read_file_data(files, mm, description, &tail_cursor, count - copied, 0,
                    &tail, KERNEL_OPEN_FILE_KIND_REGULAR, &partial_position, READ_AFTER_MISS);
                kernel_lock_release(&partial_position);
                *linux_result = tail > 0 ? (int64_t)copied + tail : (int64_t)copied;
                if (!status) kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
                return scalar_data_done(files, &description, status, borrowed);
            }
#endif
        }
    }
#if BOAROS_MAX_CPUS == 1 && (defined(__riscv) || defined(__loongarch__) || defined(BOAROS_ARCH_AARCH64))
    else if (read_resident_length(count) &&
#if defined(__riscv)
             (user_buffer & BOAROS_PAGE_MASK) == 0U &&
#endif
             (((uint64_t)(description->kind != KERNEL_OPEN_FILE_KIND_REGULAR) |
               (uint64_t)(description->block != NULL) |
               (uint64_t)(description->device != NULL)) == 0U)) {
        uint32_t open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        if (__builtin_expect((open_flags & 1U) != 0U, 0)) {
            *linux_result = -KERNEL_EBADF;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(user_buffer > ARCH_MMU_USER_LIMIT - count, 0) &&
            kernel_user_range_check(user_buffer, count)) {
            *linux_result = -KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        uint64_t opt_skip = (uint64_t)(description->file.notify_access_perm != 0) |
                            (uint64_t)((open_flags & KERNEL_FILES_O_DIRECT) != 0U) |
                            (uint64_t)(kernel_open_file_read_no_reuse(description) != 0);
        if (__builtin_expect(opt_skip == 0U, 1)) {
            size_t copied = 0;
            kernel_preempt_disable();
            uint64_t position=description->offset;
            uint64_t lock_skip = (uint64_t)(kernel_rwlock_busy_locked(&description->offset_lock.lock, 1) != 0) |
                                 (uint64_t)(count>=BOAROS_PAGE_SIZE && (position&BOAROS_PAGE_MASK))
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                               | (uint64_t)(description->read_sequential != 0U)
                               | description->readahead_cookie
#endif
                               ;
            if (__builtin_expect(lock_skip == 0U, 1)) {
                copied=read_resident_pages(&description->file,mm,position,&iov,(size_t)count);
                description->offset=position+copied;
            }
            kernel_preempt_enable();
            if (__builtin_expect(copied != 0U, 1)) {
                kernel_vfs_file_accessed(&description->file,
                    open_flags & ~(0100U | 0200U | 0400U | 01000U | 02000000U));
                KERNEL_FILES_NOTE(files, read_chunks,
                    ((position&BOAROS_PAGE_MASK)+copied+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT);
                KERNEL_FILES_NOTE(files, bytes_read, copied);
                *linux_result = (int64_t)copied;
                kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
                return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
            }
        }
    }
#endif
#endif
    if ((description->kind==KERNEL_OPEN_FILE_KIND_EVENTFD || description->kind==KERNEL_OPEN_FILE_KIND_TIMERFD || description->kind==KERNEL_OPEN_FILE_KIND_SIGNALFD) &&
        (kernel_user_range_check(user_buffer,(size_t)count) || scalar_empty_range_fault(user_buffer,count))) {
        *linux_result=-KERNEL_EFAULT;KERNEL_FILES_NOTE(files,read_failures,1);
        return scalar_data_done(files,&description,KERNEL_FILES_STATUS_OK,borrowed);
    }
    if (description->kind==KERNEL_OPEN_FILE_KIND_REGULAR && !description->block && !description->device) {
        if (!kernel_open_file_readable(description)) {
            *linux_result=-KERNEL_EBADF;
            KERNEL_FILES_NOTE(files,read_failures,1);
            return scalar_data_done(files,&description,KERNEL_FILES_STATUS_OK,borrowed);
        }
        struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
        status=read_file_data(files,mm,description,&cursor,count,1,linux_result,
            KERNEL_OPEN_FILE_KIND_REGULAR,NULL,tried_resident ? READ_AFTER_MISS : READ_NORMAL);
    } else {
        status=read_pinned(files,mm,&description,&iov,1U,count,1,
            linux_result,0U,0,0,NULL,NULL);
    }
    if (!status && *linux_result>0 && description)
        kernel_vfs_notify_file(&description->file,VFS_NOTIFY_ACCESS);
    return scalar_data_done(files, &description, status, borrowed);
}

enum positioned_read_mode {
    POSITIONED_READ_VECTOR,
    POSITIONED_READ_SCALAR,
    POSITIONED_READ_AIO_SCALAR,
};

#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_USER_SMP
static __attribute__((noinline))
#else
static inline __attribute__((always_inline))
#endif
enum kernel_files_status pread_file_data(
    struct kernel_files *files, struct kernel_mm *mm, struct kernel_open_file_description *description,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count, int64_t offset,
    uint32_t flags, int64_t *linux_result, bool tried_resident)
{
    enum kernel_open_file_kind kind=description->kind;
    uint64_t position=(uint64_t)offset;
    if (kind == KERNEL_OPEN_FILE_KIND_REGULAR) {
        kernel_open_file_read_begin(description, position);
        kernel_vfs_file_accessed(&description->file,flags);
    }
    uint64_t request = count > KERNEL_FILES_MAX_RW_COUNT
                  ? KERNEL_FILES_MAX_RW_COUNT
                  : count;
    if (flags&KERNEL_FILES_O_DIRECT) {
        struct kernel_uaccess_iov_cursor direct_cursor={iov,iov_count,0,0};
        return direct_read(files,mm,description,&direct_cursor,request,position,0,linux_result);
    }
    const struct kernel_vfs_file *backing=kernel_vfs_data_file(&description->file);
    struct kernel_vfs_node *node=kernel_vfs_file_node(backing);
    uint64_t file_size = kind == KERNEL_OPEN_FILE_KIND_REGULAR && node ?
        kernel_vfs_node_size(node) : kernel_open_file_size(description);
    if (position >= file_size) {
        *linux_result = 0;
        return KERNEL_FILES_STATUS_OK;
    }
    if (request > file_size - position) {
        request = file_size - position;
    }
    if (node && (node->memory || node->hugetlb)) {
        struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0, 0};
        return memory_read(files,mm,description,node,node->memory,&cursor,request,position,0,linux_result);
    }
    struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0, 0};
    if (tried_resident)
        return disk_read(files, mm, description, backing, flags, &cursor, request, position, 0, linux_result);
    return read_disk_file(files, mm, description, backing, flags, &cursor, request, position, 0, linux_result);
}

static enum kernel_files_status pread_iov_pinned(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **description_owner,
    const struct kernel_uaccess_iovec *iov, size_t iov_count,
    uint64_t count, int64_t offset, enum positioned_read_mode mode, int64_t *linux_result);

static int vector_request_error(struct kernel_open_file_description *file,
    uint64_t position,uint64_t count,uint32_t flags, bool allow_nowait)
{
    if ((file->kind==KERNEL_OPEN_FILE_KIND_REGULAR || file->kind==KERNEL_OPEN_FILE_KIND_GENERATED) &&
        (position>INT64_MAX || count>INT64_MAX-position)) return -KERNEL_EINVAL;
    if (flags&~UINT32_C(0x1ff)) return -KERNEL_EOPNOTSUPP;
    if ((flags&(KERNEL_RWF_APPEND|KERNEL_RWF_NOAPPEND))==
        (KERNEL_RWF_APPEND|KERNEL_RWF_NOAPPEND)) return -KERNEL_EINVAL;
    if ((flags&(KERNEL_RWF_ATOMIC|KERNEL_RWF_DONTCACHE)) ||
        ((flags&KERNEL_RWF_NOWAIT) && !allow_nowait))
        return -KERNEL_EOPNOTSUPP;
    if ((flags&KERNEL_RWF_NOAPPEND) &&
        (kernel_open_file_flags(file)&KERNEL_FILES_O_APPEND) &&
        file->kind==KERNEL_OPEN_FILE_KIND_REGULAR && !kernel_vfs_file_noappend_allowed(&file->file))
        return -KERNEL_EPERM;
    return 0;
}

static enum kernel_files_status readv_request(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_iov,
    uint64_t iovcnt,
    int positioned, int64_t offset, uint32_t flags, int64_t *linux_result)
{
    KERNEL_LOCK_SCOPE(offset_guard);
    struct kernel_uaccess_iov_snapshot snapshot = {0};
    struct kernel_open_file_description *description = 0;
    enum kernel_files_status status;
    int dispatched = 0;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_FILES_NOTE(files, read_calls, 1);
    status = kernel_files_pin_data(files, fd, &description, linux_result);
    if (status != KERNEL_FILES_STATUS_OK) {
        return status;
    }
    if (*linux_result != 0) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    enum kernel_open_file_kind kind=kernel_open_file_kind(description);
    KERNEL_SERVICE_SCOPE_IF(service, !(description->device && description->device->stateless_io) &&
        !caller_snapshot(description) &&
        kind!=KERNEL_OPEN_FILE_KIND_INOTIFY && kind!=KERNEL_OPEN_FILE_KIND_REGULAR &&
        kind!=KERNEL_OPEN_FILE_KIND_SOCKET && kind!=KERNEL_OPEN_FILE_KIND_PIPE &&
        kind!=KERNEL_OPEN_FILE_KIND_EVENTFD && kind!=KERNEL_OPEN_FILE_KIND_TIMERFD &&
        kind!=KERNEL_OPEN_FILE_KIND_SIGNALFD && kind!=KERNEL_OPEN_FILE_KIND_MQUEUE);
    if (kind==KERNEL_OPEN_FILE_KIND_NAMESPACE) {
        *linux_result=(kernel_open_file_flags(description)&010000000U)?-KERNEL_EBADF:-KERNEL_EINVAL;
        status=KERNEL_FILES_STATUS_OK;
        goto out;
    }
    if (kind==KERNEL_OPEN_FILE_KIND_EPOLL || kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
        *linux_result = positioned && kind!=KERNEL_OPEN_FILE_KIND_PIDFD
            ? -KERNEL_ESPIPE : -KERNEL_EINVAL;
        status = KERNEL_FILES_STATUS_OK;
        goto out;
    }
    if (positioned && ((description->device && !description->device->positioned) ||
        kind==KERNEL_OPEN_FILE_KIND_EVENTFD || kind==KERNEL_OPEN_FILE_KIND_TIMERFD ||
        kind==KERNEL_OPEN_FILE_KIND_SIGNALFD || kind==KERNEL_OPEN_FILE_KIND_PIPE ||
        kind==KERNEL_OPEN_FILE_KIND_SOCKET)) {
        *linux_result = -KERNEL_ESPIPE;
        goto out;
    }
    if (!kernel_open_file_readable(description)) {
        *linux_result = -KERNEL_EBADF;
        status = KERNEL_FILES_STATUS_OK;
        goto out;
    }
    if (iovcnt > 1024U) {
        *linux_result = -KERNEL_EINVAL;
        status = KERNEL_FILES_STATUS_OK;
        goto out;
    }
    status=kernel_uaccess_iov_import(&snapshot,files->heap,mm,user_iov,iovcnt,linux_result);
    if (status) goto out;
    if (*linux_result) goto out;
    if (snapshot.total == 0U) {
        *linux_result = 0;
        status = KERNEL_FILES_STATUS_OK;
        goto out;
    }
#if BOAROS_MAX_CPUS == 1
    if (!positioned && !flags && snapshot.count==1 && snapshot.total<=SCALAR_CACHED_READ_MAX &&
        kind==KERNEL_OPEN_FILE_KIND_REGULAR && !description->block && !description->device &&
        !description->file.notify_access_perm) {
        struct kernel_uaccess_iov_cursor cursor={snapshot.view,1,0,0};
        size_t copied=read_cached_offset(mm,description,&cursor,snapshot.total,true);
        if (copied) {
            KERNEL_FILES_NOTE(files,read_chunks,1);
            KERNEL_FILES_NOTE(files,bytes_read,copied);
            *linux_result=(int64_t)copied;
            goto notify;
        }
    }
#endif
    bool nowait = (flags & KERNEL_RWF_NOWAIT) &&
        !(kernel_open_file_flags(description) & KERNEL_FILES_O_DIRECT) &&
        kernel_vfs_node_cache_reporting(kernel_open_file_node(description));
    if (!positioned && (kind==KERNEL_OPEN_FILE_KIND_REGULAR || kind==KERNEL_OPEN_FILE_KIND_GENERATED)) {
        if (nowait) {
            if (!kernel_mutex_try_lock(&description->offset_lock, &offset_guard)) {
                *linux_result = -KERNEL_EAGAIN;
                goto out;
            }
        } else kernel_mutex_lock(&description->offset_lock,&offset_guard);
    }
    *linux_result=vector_request_error(description,positioned?(uint64_t)offset:kernel_open_file_offset(description),
        snapshot.total,flags,nowait);
    if (*linux_result) goto out;
    if (nowait) {
        *linux_result = kernel_vfs_fanotify_access_nowait(&description->file);
        if (*linux_result) goto out;
    } else if (description->file.notify_access_perm) {
        int shared_position = offset_guard.lock != NULL;
        if (shared_position) kernel_lock_release(&offset_guard);
        *linux_result = kernel_vfs_fanotify_permission(&description->file, VFS_NOTIFY_ACCESS_PERM, NULL);
        if (*linux_result) goto out;
        if (shared_position) {
            kernel_mutex_lock(&description->offset_lock, &offset_guard);
            *linux_result = vector_request_error(description, kernel_open_file_offset(description),
                snapshot.total, flags, nowait);
            if (*linux_result) goto out;
        }
    }
    if (nowait) {
        struct kernel_uaccess_iov_cursor cursor = {snapshot.view, snapshot.count, 0, 0};
        uint64_t position = positioned ? (uint64_t)offset : kernel_open_file_offset(description);
        *linux_result = read_ready_file(files, mm, description, &cursor, snapshot.total,
            position, !positioned, true);
    } else if (positioned) {
        status = pread_iov_pinned(files, mm, &description, snapshot.view, snapshot.count,
                                  snapshot.total, offset, POSITIONED_READ_VECTOR, linux_result);
    } else if (description->device && description->device->readv) {
        status = description->device->readv(description->device_instance,
            kernel_task_current(), files, &description,
            &snapshot.allocation, mm, snapshot.view, snapshot.count,
            snapshot.total, kernel_open_file_flags(description), linux_result);
        if (*linux_result < 0) KERNEL_FILES_NOTE(files, read_failures, 1);
        else KERNEL_FILES_NOTE(files, bytes_read, (uint64_t)*linux_result);
    } else status = read_pinned(files, mm, &description,
                         snapshot.view, snapshot.count,
                         snapshot.total, 0, linux_result, 0U, 0, 0, NULL,offset_guard.lock?&offset_guard:NULL);
#if BOAROS_MAX_CPUS == 1
notify:
#endif
    dispatched = 1;
    if (!status && *linux_result>0 && description)
        kernel_vfs_notify_file(&description->file,VFS_NOTIFY_ACCESS);
out:
    if (offset_guard.lock) kernel_lock_release(&offset_guard);
    kernel_uaccess_iov_cleanup(&snapshot,files->heap);
    if (!dispatched && status == KERNEL_FILES_STATUS_OK &&
        *linux_result < 0) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
    }
    return kernel_files_release_io(files, &description, status);
}

enum kernel_files_status kernel_files_cachestat(struct kernel_files *files, struct kernel_mm *mm,
    uint32_t fd, uint64_t range_address, uint64_t stat_address, uint32_t flags,
    int64_t *linux_result)
{
    if (!kernel_files_is_live(files) || !mm || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file = NULL;
    enum kernel_files_status status = kernel_files_pin_data(files, fd, &file, linux_result);
    if (status || *linux_result) return status;
    pin = (struct kernel_files_pin_guard){files, file};
    struct { uint64_t off, len; } range;
    size_t copied;
    if (kernel_copy_from_user(mm, &range, range_address, sizeof(range), &copied))
        *linux_result = -KERNEL_EFAULT;
    else {
        struct kernel_vfs_node *node = kernel_open_file_node(file);
        if (!kernel_vfs_node_cache_reporting(node))
            *linux_result = -KERNEL_EOPNOTSUPP;
        else if (!kernel_open_file_writable(file) && !kernel_vfs_file_mincore_allowed(&file->file))
            *linux_result = -KERNEL_EPERM;
        else if (flags)
            *linux_result = -KERNEL_EINVAL;
        else {
            uint64_t first = range.off >> BOAROS_PAGE_SHIFT;
            uint64_t last = range.len ? (range.off + range.len - 1) >> BOAROS_PAGE_SHIFT :
                UINT64_MAX;
            struct kernel_page_cache_range_statistics stats;
            kernel_page_cache_range_statistics(kernel_vfs_file_page_cache(&file->file),
                node, first, last, &stats);
            if (kernel_copy_to_user(mm, stat_address, &stats, sizeof(stats), &copied))
                *linux_result = -KERNEL_EFAULT;
        }
    }
    return KERNEL_FILES_STATUS_OK;
}


enum kernel_files_status kernel_files_readv(struct kernel_files *files,
    struct kernel_mm *mm, int64_t fd, uint64_t user_iov, uint64_t iovcnt,
    int64_t *linux_result)
{
    return readv_request(files, mm, fd, user_iov, iovcnt, 0, 0, 0, linux_result);
}

enum kernel_files_status kernel_files_preadv(struct kernel_files *files,
    struct kernel_mm *mm, int64_t fd, uint64_t user_iov, uint64_t iovcnt,
    int64_t offset, int64_t *linux_result)
{
    return readv_request(files, mm, fd, user_iov, iovcnt, 1, offset, 0, linux_result);
}

enum kernel_files_status kernel_files_preadv2(struct kernel_files *files,struct kernel_mm *mm,
    int64_t fd,uint64_t iov,uint64_t count,int64_t offset,uint32_t flags,int64_t *result)
{ return readv_request(files,mm,fd,iov,count,offset!=-1,offset,flags,result); }

static enum kernel_files_status pread_iov_pinned(
    struct kernel_files *files,
    struct kernel_mm *mm,
    struct kernel_open_file_description **description_owner,
    const struct kernel_uaccess_iovec *iov, size_t iov_count,
    uint64_t count,
    int64_t offset, enum positioned_read_mode mode,
    int64_t *linux_result)
{
    struct kernel_open_file_description *description = *description_owner;
    int scalar = mode != POSITIONED_READ_VECTOR;
    /* pin覆盖本次请求；kind只在OFD发布前设置。 */
    const enum kernel_open_file_kind kind = description->kind;
    if (kind == KERNEL_OPEN_FILE_KIND_SECRETMEM || kind == KERNEL_OPEN_FILE_KIND_IO_URING) {
        *linux_result = -KERNEL_ESPIPE;
        return KERNEL_FILES_STATUS_OK;
    }
    if(kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        if(offset<0){*linux_result=-KERNEL_EINVAL;return KERNEL_FILES_STATUS_OK;}
        return mqueue_read_text(files,mm,description,iov,iov_count,count,(uint64_t)offset,0,scalar,linux_result);
    }
    if (description->block) {
        if (offset < 0) { *linux_result = -KERNEL_EINVAL; return KERNEL_FILES_STATUS_OK; }
        if (scalar && kernel_open_file_readable(description) &&
            (kernel_user_range_check(iov[0].base,count) || scalar_empty_range_fault(iov[0].base,count))) {
            *linux_result=-KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files,read_failures,1);
            return KERNEL_FILES_STATUS_OK;
        }
        enum kernel_files_status status = kernel_block_file_io(description, mm, iov, iov_count,
            count, 0, 1, offset, linux_result);
        if (!status) {
            if (*linux_result < 0) KERNEL_FILES_NOTE(files, read_failures, 1);
            else KERNEL_FILES_NOTE(files, bytes_read, (uint64_t)*linux_result);
        }
        return status;
    }
    KERNEL_SERVICE_SCOPE_IF(service, !description->proc_page_stream && !caller_snapshot(description) &&
        !(description->device && description->device->stateless_io) && kind != KERNEL_OPEN_FILE_KIND_REGULAR &&
        kind != KERNEL_OPEN_FILE_KIND_SOCKET && kind != KERNEL_OPEN_FILE_KIND_PIPE &&
        kind != KERNEL_OPEN_FILE_KIND_EVENTFD && kind != KERNEL_OPEN_FILE_KIND_TIMERFD &&
        kind != KERNEL_OPEN_FILE_KIND_SIGNALFD && kind != KERNEL_OPEN_FILE_KIND_MQUEUE);

    if(kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
        *linux_result=-KERNEL_EINVAL;return KERNEL_FILES_STATUS_OK;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_EPOLL) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        *linux_result = -KERNEL_ESPIPE;
        return KERNEL_FILES_STATUS_OK;
    }
    if ((kind == KERNEL_OPEN_FILE_KIND_REGULAR ||
         kind == KERNEL_OPEN_FILE_KIND_GENERATED) &&
        !kernel_open_file_readable(description)) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        *linux_result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    if (offset < 0) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind ==
            KERNEL_OPEN_FILE_KIND_DIRECTORY) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        *linux_result = -KERNEL_EISDIR;
        return KERNEL_FILES_STATUS_OK;
    }
    if ((description->device && !description->device->positioned) ||
        (kind == KERNEL_OPEN_FILE_KIND_EVENTFD || kind == KERNEL_OPEN_FILE_KIND_TIMERFD || kind == KERNEL_OPEN_FILE_KIND_SIGNALFD) ||
        kind == KERNEL_OPEN_FILE_KIND_PIPE ||
        kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        *linux_result = -KERNEL_ESPIPE;
        return KERNEL_FILES_STATUS_OK;
    }
    if (scalar && (kernel_user_range_check(iov[0].base, (size_t)count) !=
            KERNEL_UACCESS_STATUS_OK || scalar_empty_range_fault(iov[0].base, count))) {
        *linux_result = -KERNEL_EFAULT;
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
    if (mode == POSITIONED_READ_SCALAR && description->file.notify_access_perm) {
        *linux_result = kernel_vfs_fanotify_permission(&description->file, VFS_NOTIFY_ACCESS_PERM, NULL);
        if (*linux_result) return KERNEL_FILES_STATUS_OK;
    }
    if (count == 0U && !description->proc_page_stream) {
        *linux_result = 0;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_GENERATED) {
        KERNEL_LOCK_SCOPE(offset_guard);
        kernel_mutex_lock(&description->offset_lock, &offset_guard);
        struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0U, 0U};
        uint64_t capped = count > KERNEL_FILES_MAX_RW_COUNT
                            ? KERNEL_FILES_MAX_RW_COUNT : count;
        return generated_read(files, mm, description, &cursor, capped,
                              (uint64_t)offset, 0, linux_result);
    }
    if (description->device && description->device->positioned) {
        return read_pinned(files, mm, description_owner, iov, iov_count, count, 0,
                           linux_result, 0U, 0, 0, NULL, NULL);
    }
    return pread_file_data(files,mm,description,iov,iov_count,count,offset,
        kernel_open_file_flags(description),linux_result,false);
}

enum kernel_files_status kernel_files_pread(
    struct kernel_files *files, struct kernel_mm *mm, int64_t fd,
    uint64_t user_buffer, uint64_t count, int64_t offset,
    int64_t *linux_result)
{
    struct kernel_open_file_description *description = 0;
    enum kernel_files_status status;
    bool borrowed;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_NOTE(files, read_calls, 1);
    status = scalar_data_file(files, fd, &description, linux_result, &borrowed);
    if (status != KERNEL_FILES_STATUS_OK) return status;
    if (*linux_result != 0) {
        KERNEL_FILES_NOTE(files, read_failures, 1);
        return KERNEL_FILES_STATUS_OK;
    }
#if BOAROS_MAX_CPUS == 1 || ARCH_UACCESS_NATIVE || defined(__loongarch__)
    if (__builtin_expect(count > 0U &&
            count <= (BOAROS_MAX_CPUS > 1 ? SCALAR_CACHED_READ_MAX : KERNEL_PAGE_CACHE_RESIDENT_READ_BYTES) && offset >= 0 &&
            description->kind == KERNEL_OPEN_FILE_KIND_REGULAR &&
            !description->block && !description->device, 1)) {
        uint32_t open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        if (__builtin_expect((open_flags & 1U) != 0U, 0)) {
            *linux_result = -KERNEL_EBADF;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(user_buffer > ARCH_MMU_USER_LIMIT - count, 0) &&
            kernel_user_range_check(user_buffer, count)) {
            *linux_result = -KERNEL_EFAULT;
            KERNEL_FILES_NOTE(files, read_failures, 1);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(!description->file.notify_access_perm &&
                !(open_flags & KERNEL_FILES_O_DIRECT) &&
                !kernel_open_file_read_no_reuse(description), 1)) {
            uint64_t pos = (uint64_t)offset;
            bool complete = true;
            size_t copied = 0;
            bool tried_resident = false;
            /* Short positioned reads train the single-CPU header predictor
             * in read_disk_file. Keep that path and its actual read result. */
            if (BOAROS_MAX_CPUS > 1 || count > 512U) {
#if BOAROS_MAX_CPUS == 1
                KERNEL_IRQ_SCOPE(irq);
#endif
                bool allow_fast = true;
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                bool seq_hit = false;
                unsigned state = __atomic_load_n(&description->read_sequential, __ATOMIC_RELAXED);
                if (state) {
#if BOAROS_USER_SMP
                    if (state & READ_POSITIONED_DEMAND) {
                        seq_hit = !(state & (READ_FORWARD_SEEK | READ_WIDE)) &&
                            pos == __atomic_load_n(&description->read_end, __ATOMIC_RELAXED);
                    } else
#endif
                    {
#if BOAROS_MAX_CPUS > 1 && !BOAROS_USER_SMP
                        KERNEL_RAW_SCOPE(prediction, &description->offset_lock.lock.metadata);
                        state = __atomic_load_n(&description->read_sequential, __ATOMIC_RELAXED);
#endif
                        uint64_t end_off = pos + count;
                        uint64_t next_unread = (end_off >> BOAROS_PAGE_SHIFT) + !!(end_off & BOAROS_PAGE_MASK);
                        uint64_t ahead = __atomic_load_n(&description->readahead_end, __ATOMIC_RELAXED);
                        unsigned lead = __atomic_load_n(&description->readahead_pages, __ATOMIC_RELAXED) >> 1;
                        if (!lead) lead = 1U;
                        size_t within = pos & BOAROS_PAGE_MASK;
                        bool owner = BOAROS_MAX_CPUS == 1 &&
                            kernel_open_file_read_narrow_window(description, pos, count, true) ==
                                KERNEL_PAGE_CACHE_READ_POSITIONED_DEMAND;
                        bool same_page = BOAROS_MAX_CPUS == 1 && within &&
                            count < BOAROS_PAGE_SIZE - within;
                        bool tail = BOAROS_USER_SMP && (state & READ_TAIL_COVERED) &&
                            next_unread <= ahead;
                        /* A hit inside the current page cannot advance a queued
                         * window. A positioned producer advances on its own miss. */
                        seq_hit = !(state & (READ_FORWARD_SEEK | READ_WIDE)) &&
                            pos == __atomic_load_n(&description->read_end, __ATOMIC_RELAXED) &&
                            (owner || same_page || tail || (ahead > next_unread &&
                                ahead - next_unread > lead));
                    }
                    allow_fast = seq_hit;
                }
#endif
                if (__builtin_expect(allow_fast, 1)) {
                    tried_resident = true;
                    copied = kernel_page_cache_try_read_user(
                        kernel_vfs_data_file(&description->file), pos, mm,
                        kernel_user_buffer_address(user_buffer), (size_t)count, &complete);
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                    if (copied && complete && seq_hit) {
#if BOAROS_USER_SMP
                        /* A single table owner may still export the description
                         * during the copy. Preserve a newer seek or read hint. */
                        uint64_t previous = pos;
                        (void)__atomic_compare_exchange_n(&description->read_end, &previous,
                            pos + copied, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED);
#else
                        __atomic_store_n(&description->read_end, pos + copied, __ATOMIC_RELAXED);
#endif
                    }
#endif
                }
            }
            if (__builtin_expect(copied != 0U && complete, 1)) {
                kernel_vfs_file_accessed(&description->file,
                    open_flags & ~(0100U | 0200U | 0400U | 01000U | 02000000U));
                KERNEL_FILES_NOTE(files, read_chunks,
                    ((pos & BOAROS_PAGE_MASK) + copied + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
                KERNEL_FILES_NOTE(files, bytes_read, copied);
                *linux_result = (int64_t)copied;
                kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
                return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
            }
            if (copied != 0U) {
                /* The original range and access were checked before copying.
                 * Only the untouched suffix can fault or need a storage read. */
                KERNEL_FILES_NOTE(files, read_chunks,
                    ((pos & BOAROS_PAGE_MASK) + copied + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT);
                KERNEL_FILES_NOTE(files, bytes_read, copied);
                struct kernel_uaccess_iovec tail_iov = {
                    kernel_user_buffer_address(user_buffer) + copied, count - copied
                };
                int64_t tail = 0;
                status = pread_file_data(files, mm, description, &tail_iov, 1,
                    count - copied, (int64_t)(pos + copied), kernel_open_file_flags(description),
                    &tail, true);
                *linux_result = tail > 0 ? (int64_t)copied + tail : (int64_t)copied;
                if (!status && description)
                    kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
                return scalar_data_done(files, &description, status, borrowed);
            }
            /* Keep the descriptor and range qualification on a miss. */
            struct kernel_uaccess_iovec iov = {kernel_user_buffer_address(user_buffer), count};
            status = pread_file_data(files, mm, description, &iov, 1, count, offset,
                kernel_open_file_flags(description), linux_result, tried_resident);
            if (!status && *linux_result > 0)
                kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
            return scalar_data_done(files, &description, status, borrowed);
        }
    }
#endif
    struct kernel_uaccess_iovec iov = {kernel_user_buffer_address(user_buffer), count};
    status = pread_iov_pinned(files, mm, &description, &iov, 1,
                              count, offset, POSITIONED_READ_SCALAR, linux_result);
    if (!status && *linux_result>0 && description)
        kernel_vfs_notify_file(&description->file,VFS_NOTIFY_ACCESS);
    return scalar_data_done(files, &description, status, borrowed);
}


int kernel_files_description_writable(
    const struct kernel_open_file_description *description)
{
    uint32_t access_mode;

    if (description == 0) {
        return 0;
    }
    const enum kernel_open_file_kind kind = description->kind;
    access_mode = kernel_open_file_flags(description) & 3U;
    if (kind == KERNEL_OPEN_FILE_KIND_REGULAR ||
        kind == KERNEL_OPEN_FILE_KIND_BLOCK) {
        return access_mode == 1U || access_mode == 2U;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_GENERATED)
        return access_mode == 1U || access_mode == 2U;
    if (kind == KERNEL_OPEN_FILE_KIND_PIPE) {
        return access_mode != 0U;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
        (kind == KERNEL_OPEN_FILE_KIND_EVENTFD || kind == KERNEL_OPEN_FILE_KIND_TIMERFD || kind == KERNEL_OPEN_FILE_KIND_SIGNALFD)) {
        return access_mode == 2U;
    }
    if (description->device) {
        if (description->kind == KERNEL_OPEN_FILE_KIND_CONSOLE &&
            description->file.private_data == 0) return 1;
        return access_mode == 1U || access_mode == 2U;
    }
    return 0;
}

static int control_write_as_opener(struct kernel_open_file_description *description,
    uint64_t *offset, char *buffer, size_t size, size_t *accepted)
{
    int opener_credentials = kernel_vfs_file_control_open_credentials(&description->file);
    const struct kernel_credentials *previous = opener_credentials ?
        kernel_credentials_override(description->credentials) : 0;
    int error = kernel_open_file_control(description,1,offset,buffer,size,accepted);
    if (opener_credentials) kernel_credentials_override(previous);
    return error;
}

static enum kernel_files_status control_write(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count,
    int positioned, uint64_t requested_offset, int64_t *linux_result)
{
    size_t prefix = kernel_vfs_file_control_prefix(&description->file);
    if (prefix) {
        /* Bounded legacy writers opt into pwrite explicitly (seq_file comm
         * does not). Each writev component invokes its callback independently;
         * ignored tail bytes
         * must not be faulted in, even though the whole component is consumed. */
        if (positioned && !(prefix & KERNEL_VFS_CONTROL_PREFIX_POSITIONED)) {
            *linux_result = -KERNEL_ESPIPE; return KERNEL_FILES_STATUS_OK;
        }
        prefix &= ~KERNEL_VFS_CONTROL_PREFIX_POSITIONED;
        char buffer[67];
        if (prefix >= sizeof(buffer)) __builtin_trap();
        uint64_t total = 0;
        for (size_t i = 0; i < iov_count; i++) {
            size_t segment = iov[i].length > count - total ? (size_t)(count - total) : (size_t)iov[i].length;
            if (!segment && count) continue;
            size_t imported = segment > prefix ? prefix : segment;
            size_t copied = 0, accepted = 0;
            enum kernel_uaccess_status access = kernel_copy_from_user(mm, buffer, iov[i].base, imported, &copied);
            int error = access == KERNEL_UACCESS_STATUS_FAULT ? -KERNEL_EFAULT : 0;
            if (access != KERNEL_UACCESS_STATUS_OK && !error) return KERNEL_FILES_STATUS_STATE;
            if (!error && copied != imported) return KERNEL_FILES_STATUS_STATE;
            uint64_t offset = positioned ? requested_offset : kernel_open_file_offset(description);
            if (!error) error = control_write_as_opener(description, &offset, buffer, imported, &accepted);
            if (error) { *linux_result = total ? (int64_t)total : error; return KERNEL_FILES_STATUS_OK; }
            if (accepted != imported) return KERNEL_FILES_STATUS_STATE;
            total += segment;
            if (total == count) break;
        }
        *linux_result = (int64_t)total;
        return KERNEL_FILES_STATUS_OK;
    }

    char *buffer = 0;
    size_t copied = 0, accepted = 0;
    int result = kernel_open_file_control_permission(description, 1);
    if (result) { *linux_result = result; return KERNEL_FILES_STATUS_OK; }
    if (!count) { *linux_result = 0; return KERNEL_FILES_STATUS_OK; }
    enum kernel_heap_status allocation = kernel_heap_allocate(
        files->heap, (size_t)count, (void **)&buffer);
    if (allocation != KERNEL_HEAP_STATUS_OK) {
        if (allocation != KERNEL_HEAP_STATUS_EMPTY) return KERNEL_FILES_STATUS_STATE;
        *linux_result = -KERNEL_ENOMEM;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0, 0};
    enum kernel_uaccess_status access = kernel_copy_from_user_iov(mm, &cursor,
        buffer, (size_t)count, &copied);
    /* 先完整收集 writev；第二段 fault 不得发布首段配置或偏移。 */
    if (access != KERNEL_UACCESS_STATUS_OK || copied != count) {
        kernel_heap_release(files->heap, buffer);
        if (access != KERNEL_UACCESS_STATUS_FAULT) return KERNEL_FILES_STATUS_STATE;
        *linux_result = -KERNEL_EFAULT;
        return KERNEL_FILES_STATUS_OK;
    }
    uint64_t offset = positioned ? requested_offset : kernel_open_file_offset(description);
    result = control_write_as_opener(description, &offset,
        buffer, (size_t)count, &accepted);
    kernel_heap_release(files->heap, buffer);
    if (result) { *linux_result = result; return KERNEL_FILES_STATUS_OK; }
    if (!positioned && kernel_open_file_seek(description, offset) != KERNEL_OPEN_FILE_STATUS_OK)
        return KERNEL_FILES_STATUS_STATE;
    *linux_result = (int64_t)accepted;
    return KERNEL_FILES_STATUS_OK;
}

struct write_options { uint32_t flags;unsigned no_signal; };

static enum kernel_files_status regular_write_request(
    struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    const struct kernel_uaccess_iovec *iov,size_t iov_count,
    uint64_t count,int positioned,uint64_t requested_offset,int64_t *linux_result,
    uint64_t *accepted_end,const struct write_options *options)
{
    if (!count) { *linux_result=0; return KERNEL_FILES_STATUS_OK; }
    int append=(options->flags&KERNEL_FILES_O_APPEND)!=0;
    uint64_t offset=positioned?requested_offset:kernel_open_file_offset(description);
    struct kernel_vfs_size_limit size_limit={.maximum=kernel_task_current_fsize_limit()};
    struct kernel_vfs_user_write_result completed={0};
    int error=kernel_vfs_write_user_mode(&description->file,mm,iov,iov_count,
        (size_t)count,offset,append,!!(options->flags&KERNEL_FILES_O_DIRECT),&size_limit,&completed);
    kernel_files_size_limit_notify(&size_limit);
    if ((completed.access!=KERNEL_UACCESS_STATUS_OK &&
         completed.access!=KERNEL_UACCESS_STATUS_FAULT) || completed.written>count)
        return KERNEL_FILES_STATUS_STATE;
    KERNEL_FILES_NOTE(files,write_chunks,completed.chunks);
    if (completed.written) *accepted_end=completed.end_offset;
    if (completed.written && !positioned) description->offset=completed.end_offset;
    if (error || completed.access==KERNEL_UACCESS_STATUS_FAULT) {
        if (completed.written) KERNEL_FILES_NOTE(files,write_failures,1);
        *linux_result=completed.written?(int64_t)completed.written:
            error?error:-KERNEL_EFAULT;
    } else *linux_result=(int64_t)completed.written;
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status buffered_write_request(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    const struct kernel_uaccess_iovec *iov, size_t iov_count,
    uint64_t count, int positioned, uint64_t requested_offset,
    int64_t *linux_result, unsigned char *staging, size_t capacity,
    const struct write_options *options)
{
    uint64_t total = 0U;

    if (kernel_open_file_kind(description) == KERNEL_OPEN_FILE_KIND_GENERATED) {
        if (kernel_vfs_file_is_control(&description->file, 1))
            return control_write(files, mm, description, iov, iov_count, count,
                                 positioned, requested_offset, linux_result);
        *linux_result = -KERNEL_EIO;
        return KERNEL_FILES_STATUS_OK;
    }


    if (!description->device) return KERNEL_FILES_STATUS_STATE;
    for (size_t index = 0U; index < iov_count && total < count; index++) {
        uint64_t offset = 0U;

        while (offset < iov[index].length && total < count) {
            size_t chunk = iov[index].length - offset;
            size_t copied = 0U;
            enum kernel_uaccess_status status;

            if (chunk > count - total) {
                chunk = count - total;
            }
            if (chunk > capacity) {
                chunk = capacity;
            }
            status = kernel_copy_from_user(mm, staging,
                                            iov[index].base + offset,
                                            chunk, &copied);
            size_t written = 0U;
            int result = description->device->write(description->device_instance, kernel_task_current(), options->flags, staging, copied, &written);
            if (written > copied) return KERNEL_FILES_STATUS_STATE;
            total += written;
            offset += written;
            if (result || written < copied) {
                *linux_result = total ? (int64_t)total : result;
                return KERNEL_FILES_STATUS_OK;
            }
            if (status == KERNEL_UACCESS_STATUS_FAULT) {
                if (total != 0U) {
                    KERNEL_FILES_NOTE(files, write_failures, 1);
                }
                *linux_result = total != 0U ? (int64_t)total : -KERNEL_EFAULT;
                return KERNEL_FILES_STATUS_OK;
            }
            if (status != KERNEL_UACCESS_STATUS_OK || copied != chunk) {
                return KERNEL_FILES_STATUS_STATE;
            }
        }
    }
    *linux_result = (int64_t)total;
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status unix_write_request(struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description, struct kernel_socket *socket,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count,
    uint32_t flags, int64_t *linux_result, struct kernel_socket_message *socket_message)
{
    struct kernel_uaccess_iov_cursor cursor={iov,iov_count,0,0};
    uint64_t total=0,target=0,timeout=(flags & KERNEL_SOCKET_MSG_DONTWAIT)?0:kernel_socket_send_timeout(socket);
    if (timeout) {
        uint64_t now=kernel_time_monotonic_ns();
        target=UINT64_MAX-now<timeout?UINT64_MAX:now+timeout;
    }
    do {
        int fault=0;
        int result=kernel_socket_write_unix(&description,mm,&cursor,count-total,
            flags|KERNEL_SOCKET_MSG_DONTWAIT,&fault, socket_message);
        if (result==-KERNEL_EAGAIN && !(flags & KERNEL_SOCKET_MSG_DONTWAIT)) {
            uint64_t now=target?kernel_time_monotonic_ns():0;
            result=target && now>=target?-KERNEL_EAGAIN:kernel_socket_wait_ready(socket,
                KERNEL_POLLOUT,target,flags);
            if (!result) continue;
            if (total && result==-KERNEL_ERESTARTSYS)
                kernel_signal_clear_syscall_restart(kernel_task_current());
        }
        if (result<0) {
            if (!total && result==-KERNEL_EPIPE && kernel_socket_is_stream(socket) &&
                !(flags&KERNEL_SOCKET_MSG_NOSIGNAL))
                (void)kernel_signal_send_task(kernel_task_current(),13U,0);
            *linux_result=total?(int64_t)total:result;
            return KERNEL_FILES_STATUS_OK;
        }
        total+=(uint64_t)result;
        if (result>0) KERNEL_FILES_NOTE(files,write_chunks,1);
        if (!result || fault) break;
    } while (total<count);
    *linux_result=(int64_t)total;
    return KERNEL_FILES_STATUS_OK;
}

/* A 64 KiB user buffer can span an additional page when unaligned. */
enum { TCP_USER_TRANSFER_MAX=65536U, TCP_USER_SHORT_WRITE=256,
       TCP_USER_PINS_MAX=TCP_USER_TRANSFER_MAX/BOAROS_PAGE_SIZE+1
};
struct tcp_user_batch {
    struct kernel_mm_user_pin pins[TCP_USER_PINS_MAX];
    uint64_t pages[TCP_USER_PINS_MAX];
    struct kernel_socket_write_segment segments[TCP_USER_PINS_MAX];
};
_Static_assert(sizeof(struct tcp_user_batch) <= BOAROS_PAGE_SIZE, "TCP pin workspace");
_Static_assert(TCP_USER_PINS_MAX <= KERNEL_MM_USER_READ_BATCH+1, "TCP pin batch limit");

static unsigned tcp_append_user_segment(struct kernel_socket_write_segment *segments,
    unsigned count,const void *data,uint32_t length)
{
    if (count && (uintptr_t)segments[count-1].data+segments[count-1].size==(uintptr_t)data) {
        segments[count-1].size+=length;
        return count;
    }
    segments[count]=(struct kernel_socket_write_segment){data,length};
    return count+1;
}

static int tcp_write_user_batch(struct kernel_mm *mm,
    struct kernel_socket_write_request *request, struct kernel_task_io_buffer *workspace,
    struct kernel_uaccess_iov_cursor *cursor,uint32_t size,uint32_t flags,int *fault)
{
    if (!workspace->allocator && kernel_task_io_buffer_acquire(workspace,mm->allocator)!=KERNEL_TASK_STATUS_OK)
        return -KERNEL_ENOMEM;
    struct tcp_user_batch *batch=workspace->data;
    struct kernel_uaccess_iov_cursor gather=*cursor;
    unsigned pins=0,resident_pins=0,segments=0;
    uint32_t prepared=0;
    int result=0;
    uint64_t start;
    if (size>BOAROS_PAGE_SIZE && kernel_uaccess_iov_span(&gather,size,&start) &&
        size<=gather.iov[gather.index].length-gather.offset) {
        uint64_t skew=start&BOAROS_PAGE_MASK;
        unsigned pages=(unsigned)((skew+size+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT);
        if (pages>TCP_USER_PINS_MAX) __builtin_trap();
        unsigned first_batch=pages<KERNEL_MM_USER_READ_BATCH?pages:KERNEL_MM_USER_READ_BATCH;
        resident_pins=kernel_mm_try_pin_user_read_batch(mm,start-skew,first_batch,batch->pins);
        pins=resident_pins;
        if (resident_pins==first_batch && resident_pins<pages)
            pins+=kernel_mm_try_pin_user_read_batch(mm,start-skew+(uint64_t)resident_pins*BOAROS_PAGE_SIZE,
                1,&batch->pins[resident_pins]);
        COST_ADD(USER_RESOLUTIONS,pins);COST_IO_ADD(4,pins);
        /* The batch is a resident prefix. Submit it before resolving a
         * missing mapping or waiting for an address-space editor. */
        for (unsigned i=0;i<pins;i++) {
            unsigned length=(unsigned)(BOAROS_PAGE_SIZE-skew);
            if (length>size-prepared) length=size-prepared;
            const void *data=(const unsigned char *)batch->pins[i].page+skew;
            segments=tcp_append_user_segment(batch->segments,segments,data,length);
            prepared+=length;
            skew=0;
        }
        gather.offset+=prepared;
    }
    while (!resident_pins && prepared<size) {
        uint64_t address;
        size_t length=kernel_uaccess_iov_span(&gather,size-prepared,&address);
        if (!length) __builtin_trap();
        uint64_t page=address & ~(uint64_t)BOAROS_PAGE_MASK;
        unsigned index=0;
        while (index<pins && batch->pages[index]!=page) index++;
        if (index==pins) {
            if (pins==TCP_USER_PINS_MAX || segments==TCP_USER_PINS_MAX) break;
            struct kernel_mm_user_pin *pin=&batch->pins[pins];
            *pin=(struct kernel_mm_user_pin){0};
            enum kernel_uaccess_status access;
            if (!pins) access=kernel_uaccess_pin_user_page(mm,address,KERNEL_MM_READ,pin);
            else {
                /* An editor can be draining earlier pins. Submit their prefix
                 * before faulting or waiting for the next mapping. */
                COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);
                enum kernel_mm_status status=kernel_mm_pin_user_page(mm,address,KERNEL_MM_READ,pin);
                if (status==KERNEL_MM_STATUS_NOT_MAPPED || status==KERNEL_MM_STATUS_ACCESS ||
                    status==KERNEL_MM_STATUS_CONFLICT || status==KERNEL_MM_STATUS_ADDRESS_SPACE ||
                    status==KERNEL_MM_STATUS_BUS_FAULT || status==KERNEL_MM_STATUS_NO_MEMORY) break;
                if (status) __builtin_trap();
                access=KERNEL_UACCESS_STATUS_OK;
            }
            if (access) {
                if (access!=KERNEL_UACCESS_STATUS_FAULT) __builtin_trap();
                *fault=1;if (!prepared) result=-KERNEL_EFAULT;break;
            }
            batch->pages[pins++]=page;
        }
        const void *data=(const unsigned char *)batch->pins[index].page+(address&BOAROS_PAGE_MASK);
        /* Source pages stay pinned through COPY. Contiguous kernel addresses
         * can share a fragment across page boundaries. */
        if (segments==TCP_USER_PINS_MAX && (uintptr_t)batch->segments[segments-1].data+
            batch->segments[segments-1].size!=(uintptr_t)data) break;
        segments=tcp_append_user_segment(batch->segments,segments,data,(uint32_t)length);
        prepared+=(uint32_t)length;gather.offset+=length;
    }
    flags|=(!*fault && prepared<size)?KERNEL_SOCKET_IO_MORE:0;
#if BOAROS_USER_SMP
    int detached=prepared && kernel_socket_stream_preparev(request,batch->segments,segments,prepared);
    if (prepared && !detached)
#else
    if (prepared)
#endif
        result=kernel_socket_stream_commitv(request,batch->segments,segments,flags);
    if (resident_pins) {
        if (pins>resident_pins) kernel_mm_unpin_user_page(&batch->pins[pins-1]);
        kernel_mm_unpin_user_read_batch(batch->pins,resident_pins);
    }
    else while (pins) kernel_mm_unpin_user_page(&batch->pins[--pins]);
#if BOAROS_USER_SMP
    /* The request now owns the final payload; even a busy shard no longer
     * makes the address-space editor wait for this send's user pins. */
    if (detached) result=kernel_socket_stream_publish(request,flags);
#endif
    /* Commit the gathered cursor only when the protocol accepts the whole
     * prefix. A short accept still advances by exactly the accepted bytes. */
    if (result<=0) return result;
    unsigned left=(unsigned)result;
    if (left>prepared) __builtin_trap();
    if (left==prepared) {
        *cursor=gather;
        return result;
    }
    while (left) {
        uint64_t address;
        size_t length=kernel_uaccess_iov_span(cursor,left,&address);
        if (!length) __builtin_trap();
        cursor->offset+=length;
        left-=(unsigned)length;
    }
    return result;
}

/* Coalesce only when one page would need more protocol fragments than the
 * direct workspace can retain. A contiguous vector keeps the pinned path. */
static int tcp_fragmented_prefix(struct kernel_uaccess_iov_cursor cursor,uint64_t remaining,unsigned fragments)
{
    if (cursor.count-cursor.index<=fragments) return 0;
    size_t limit=remaining<BOAROS_PAGE_SIZE?(size_t)remaining:BOAROS_PAGE_SIZE;
    uint64_t end=0;unsigned runs=0;
    while (limit) {
        uint64_t address;size_t length=kernel_uaccess_iov_span(&cursor,limit,&address);
        if (!length) __builtin_trap();
        if ((!runs || address!=end) && ++runs>fragments) return 1;
        end=address+length;cursor.offset+=length;limit-=length;
    }
    return 0;
}

static __attribute__((noinline)) enum kernel_files_status tcp_write_request(
    struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description *description,struct kernel_socket *socket,
    const struct kernel_uaccess_iovec *iov,size_t iov_count,uint64_t count,
    uint32_t flags,int64_t *linux_result)
{
    struct kernel_socket_write_request request;
    struct kernel_task_io_buffer buffer={0};
    struct kernel_uaccess_iov_cursor cursor={iov,iov_count,0,0};
    enum kernel_files_status status=KERNEL_FILES_STATUS_OK;
    uint64_t total=0,target=0,timeout=(flags&KERNEL_SOCKET_MSG_DONTWAIT)?0:kernel_socket_send_timeout(socket);
    int fault=0;
    size_t staged=0,consumed=0;
    int stage_short=0;
#if ARCH_UACCESS_NATIVE && BOAROS_MAX_CPUS == 1
    /* The native user copy avoids loaning a physical page for a short
     * scalar buffer. Longer sends still copy once into final TCP segments. */
    stage_short=count && count<=TCP_USER_SHORT_WRITE && iov_count==1 &&
        count<=BOAROS_PAGE_SIZE-(iov[0].base&BOAROS_PAGE_MASK);
#elif ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
    /* Short vectors use the task's retained buffer instead of borrowing
     * physical pages and carrying them through protocol ownership. */
    stage_short=count && count<=TCP_USER_SHORT_WRITE;
#endif
    if (timeout) {
        uint64_t now=kernel_time_monotonic_ns();
        target=UINT64_MAX-now<timeout?UINT64_MAX:now+timeout;
    }
    do {
        int compact=stage_short || staged>consumed ||
            tcp_fragmented_prefix(cursor,count-total,TCP_USER_PINS_MAX);
        size_t chunk=staged-consumed;
        if (!chunk && count) {
            size_t limit=compact?BOAROS_PAGE_SIZE:TCP_USER_TRANSFER_MAX;
            chunk=count-total<limit?(size_t)(count-total):limit;
        }
        int result=description ?
            kernel_socket_stream_begin_reserve(&request,&description,socket,(uint32_t)chunk,flags) :
            kernel_socket_stream_reserve(&request,(uint32_t)chunk,flags);
        if (result>=0) {
            if (!count) { *linux_result=0;break; }
            if (!result || (size_t)result>chunk) { status=KERNEL_FILES_STATUS_STATE;break; }
            chunk=(size_t)result;
            if (!compact) {
                result=tcp_write_user_batch(mm,&request,&buffer,&cursor,(uint32_t)chunk,
                    flags|((total+chunk<count)?KERNEL_SOCKET_IO_MORE:0),&fault);
#if defined(__riscv) || defined(__loongarch__)
                if (result==-KERNEL_EFAULT && fault) {
                    uint64_t address;
                    if (!kernel_uaccess_iov_span(&cursor,1,&address)) __builtin_trap();
                    if (kernel_mm_local_secret_address(mm,address)) {
                        compact=1;
                        if (chunk>BOAROS_PAGE_SIZE) chunk=BOAROS_PAGE_SIZE;
                        if (buffer.wipe_bytes<chunk) buffer.wipe_bytes=(uint32_t)chunk;
                    }
                }
#endif
            }
            if (compact) {
                if (staged==consumed) {
                    if (!buffer.allocator && kernel_task_io_buffer_acquire(&buffer,mm->allocator)!=KERNEL_TASK_STATUS_OK) {
                        *linux_result=total?(int64_t)total:-KERNEL_ENOMEM;break;
                    }
                    /* A native copy may also read a secret mapping. */
                    if (stage_short) buffer.wipe_bytes=(uint32_t)count;
                    size_t copied=0;
                    enum kernel_uaccess_status access=kernel_copy_from_user_iov(mm,&cursor,buffer.data,chunk,&copied);
                    if ((access!=KERNEL_UACCESS_STATUS_OK && access!=KERNEL_UACCESS_STATUS_FAULT) ||
                        copied>chunk || (!access && copied!=chunk)) {status=KERNEL_FILES_STATUS_STATE;break;}
                    fault=access==KERNEL_UACCESS_STATUS_FAULT;
                    if (!copied) {*linux_result=total?(int64_t)total:-KERNEL_EFAULT;break;}
                    staged=copied;consumed=0;chunk=copied;
                }
                result=kernel_socket_stream_commit(&request,(const unsigned char *)buffer.data+consumed,
                    (uint32_t)chunk,flags|((!fault && total+chunk<count)?KERNEL_SOCKET_IO_MORE:0));
            }
        }
        if (result==-KERNEL_EAGAIN && !(flags&KERNEL_SOCKET_MSG_DONTWAIT)) {
            uint64_t now=target?kernel_time_monotonic_ns():0;
            result=target && now>=target?-KERNEL_EAGAIN:
                kernel_socket_wait_ready(socket,KERNEL_POLLOUT,target,flags);
            if (!result) continue;
            if (total && result==-KERNEL_ERESTARTSYS) kernel_signal_clear_syscall_restart(kernel_task_current());
        }
        if (result<0) { *linux_result=total?(int64_t)total:result;break; }
        if (!result || (size_t)result>chunk) { status=KERNEL_FILES_STATUS_STATE;break; }
        if (compact) consumed+=(size_t)result;
        KERNEL_FILES_NOTE(files,write_chunks,1);
        /* Compact copying was already charged by the common uaccess helper. */
        if (!compact) {COST_ADD(COPY_FROM_USER,result);COST_IO_ADD(3,result);}
        total+=(uint64_t)result;*linux_result=(int64_t)total;
        if (fault || ((size_t)result<chunk && (flags&KERNEL_SOCKET_MSG_DONTWAIT))) break;
    } while (total<count);
    kernel_socket_stream_finish(&request);
    if (buffer.allocator) kernel_task_io_buffer_release(&buffer);
    return status;
}

static __attribute__((noinline)) enum kernel_files_status non_socket_write_request(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    const struct kernel_uaccess_iovec *iov, size_t iov_count,
    uint64_t count, int positioned, uint64_t requested_offset,
    int64_t *linux_result, const struct kernel_lock_guard *borrowed,
    const struct write_options *options)
{
    const enum kernel_open_file_kind kind=description->kind;
    KERNEL_LOCK_SCOPE(offset_guard);
    if (((!positioned || (options->flags&KERNEL_FILES_O_DSYNC)) &&
         kind == KERNEL_OPEN_FILE_KIND_REGULAR) || kind == KERNEL_OPEN_FILE_KIND_GENERATED) {
        if (!regular_borrows_offset(description,borrowed))
            kernel_mutex_lock(&description->offset_lock, &offset_guard);
    }
    enum kernel_files_status status;
    uint64_t accepted_end=0;
    if (kind==KERNEL_OPEN_FILE_KIND_REGULAR) {
        status=regular_write_request(files,mm,description,iov,iov_count,count,
            positioned,requested_offset,linux_result,&accepted_end,options);
    } else {
        unsigned char small[KERNEL_FILES_WRITE_STAGING];
        unsigned char *staging = small;
        size_t capacity = sizeof(small);
        status=buffered_write_request(files,mm,description,iov,iov_count,count,
            positioned,requested_offset,linux_result,staging,capacity,options);
    }
    if (status == KERNEL_FILES_STATUS_OK) COST_IO_ADD(2, *linux_result > 0 ? (uint64_t)*linux_result : 0);
    if (status == KERNEL_FILES_STATUS_OK && *linux_result > 0 &&
        kind == KERNEL_OPEN_FILE_KIND_REGULAR &&
        (options->flags & KERNEL_FILES_O_DSYNC) != 0U) {
        int datasync = (options->flags & KERNEL_FILES_O_SYNC) !=
                        KERNEL_FILES_O_SYNC;
        const struct kernel_lock_guard *borrow = offset_guard.lock ? &offset_guard : borrowed;
        int error = kernel_vfs_sync_range_borrowing(&description->file,
            accepted_end-(uint64_t)*linux_result,accepted_end,datasync,
            &description->observed_writeback_error,borrow);
        /* generic_write_sync returns the error after accepted bytes have
         * advanced the OFD offset, including a prefix before usercopy fault. */
        if (error != 0) *linux_result = error;
    }
    return status;
}

static enum kernel_files_status write_socket_pinned(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description, struct kernel_socket *socket,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count,
    uint32_t flags, int64_t *linux_result, struct kernel_socket_message *message)
{
    /* Snapshot blocking mode once while the description is pinned. */
    if (!(flags & KERNEL_SOCKET_MSG_DONTWAIT) &&
        (kernel_open_file_flags(description) & KERNEL_FILES_O_NONBLOCK))
        flags |= KERNEL_SOCKET_MSG_DONTWAIT;
    int preserves_messages=kernel_socket_preserves_messages(socket);
    COST_SCOPE(write_cost, OPERATION_TICKS);
    COST_IO_SCOPE(io_cost, preserves_messages ? 2 : 1);
    COST_IO_ADD(0, 1); COST_IO_ADD(1, count);
    enum kernel_files_status status=KERNEL_FILES_STATUS_OK;
    if (preserves_messages)
        *linux_result=kernel_socket_write_datagram(&description,mm,iov,iov_count,
            count,flags,0,message);
    else if (kernel_socket_is_tcp(socket))
        status=tcp_write_request(files,mm,description,socket,iov,iov_count,count,flags,linux_result);
    else
        status=unix_write_request(files,mm,description,socket,iov,iov_count,count,
            flags,linux_result,message);
    if (status==KERNEL_FILES_STATUS_OK)
        COST_IO_ADD(2, *linux_result>0 ? (uint64_t)*linux_result : 0);
    return status;
}

static inline __attribute__((always_inline)) enum kernel_files_status write_pipe(struct kernel_mm *mm,
    struct kernel_open_file_description *description, const struct kernel_uaccess_iovec *iov,
    size_t iov_count, uint64_t count, uint32_t flags, int no_signal, int64_t *result)
{
    COST_SCOPE(write_cost, OPERATION_TICKS);
    COST_IO_SCOPE(io_cost, 3);
    COST_IO_ADD(0, 1); COST_IO_ADD(1, count);
    struct kernel_pipe_result completed;
    if (kernel_pipe_writev(description->pipe,mm,iov,iov_count,count,flags,&completed))
        return KERNEL_FILES_STATUS_STATE;
    if (((completed.broken && !no_signal) || completed.bytes == -KERNEL_ERESTARTSYS) &&
        kernel_files_pipe_result(completed.bytes,completed.broken && !no_signal))
        return KERNEL_FILES_STATUS_STATE;
    *result = completed.bytes;
    if (*result > 0 && description->file.private_data &&
        !kernel_vfs_mount_is_readonly(description->file.mount)) {
        int error=kernel_vfs_file_modified(&description->file,0,0);
        if (error) *result=error;
    }
    COST_IO_ADD(2,*result>0?(uint64_t)*result:0);
    return KERNEL_FILES_STATUS_OK;
}

static inline enum kernel_files_status discard_device_write(
    struct kernel_open_file_description *description, uint32_t flags,
    size_t count, int64_t *linux_result)
{
    size_t consumed=0;
    int result=description->device->write(description->device_instance,kernel_task_current(),
        flags,NULL,count,&consumed);
    if (consumed>count) return KERNEL_FILES_STATUS_STATE;
    *linux_result=result && !consumed ? result : (int64_t)consumed;
    COST_IO_ADD(2,consumed);
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status write_request(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *description,
    const struct kernel_uaccess_iovec *iov, size_t iov_count,
    uint64_t count, int positioned, uint64_t requested_offset,
    int64_t *linux_result, uint32_t socket_flags,const struct kernel_lock_guard *borrowed, struct kernel_socket_message *socket_message,uint32_t rwf)
{
    if(description->device && !description->device->write && !description->device->writev){
        *linux_result=-KERNEL_EINVAL;return KERNEL_FILES_STATUS_OK;
    }
    const enum kernel_open_file_kind kind = description->kind;
    if (kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
        if (rwf&KERNEL_RWF_NOSIGNAL) socket_flags|=KERNEL_SOCKET_MSG_NOSIGNAL;
        return write_socket_pinned(files,mm,description,description->socket,
            iov,iov_count,count,socket_flags,linux_result,socket_message);
    }
    if (kind == KERNEL_OPEN_FILE_KIND_PIPE)
        return write_pipe(mm,description,iov,iov_count,count,
            __atomic_load_n(&description->open_flags,__ATOMIC_RELAXED),
            !!(rwf&KERNEL_RWF_NOSIGNAL),linux_result);
    struct write_options options={.flags=kernel_open_file_flags(description),
        .no_signal=!!(rwf&KERNEL_RWF_NOSIGNAL)};
    if (kind==KERNEL_OPEN_FILE_KIND_REGULAR && kernel_vfs_file_mount_synchronous(&description->file))
        options.flags|=KERNEL_FILES_O_SYNC;
    if (rwf&KERNEL_RWF_NOAPPEND) options.flags&=~KERNEL_FILES_O_APPEND;
    else if (rwf&KERNEL_RWF_APPEND) options.flags|=KERNEL_FILES_O_APPEND;
    if (rwf&KERNEL_RWF_SYNC) options.flags|=KERNEL_FILES_O_SYNC;
    else if (rwf&KERNEL_RWF_DSYNC) options.flags|=KERNEL_FILES_O_DSYNC;
    if (description->block) {
        enum kernel_files_status status=kernel_block_file_io(description,mm,iov,iov_count,
            count,1,positioned,requested_offset,linux_result);
        if (!status && *linux_result>0 && (rwf&(KERNEL_RWF_SYNC|KERNEL_RWF_DSYNC)) &&
            !(kernel_open_file_flags(description)&KERNEL_FILES_O_DSYNC)) {
            int error=kernel_block_file_sync(description);if (error) *linux_result=error;
        }
        return status;
    }
    if(kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        *linux_result=kernel_open_file_writable(description)?-KERNEL_EINVAL:-KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    if(kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
        *linux_result=-KERNEL_EINVAL;return KERNEL_FILES_STATUS_OK;
    }
    if ((kind==KERNEL_OPEN_FILE_KIND_EVENTFD || kind==KERNEL_OPEN_FILE_KIND_TIMERFD)) {
        *linux_result=kernel_event_fd_io(description,mm,iov,iov_count,count,1);
        return KERNEL_FILES_STATUS_OK;
    }
    KERNEL_SERVICE_SCOPE_IF(service, !(description->device && description->device->stateless_io) &&
        kind != KERNEL_OPEN_FILE_KIND_REGULAR);
    COST_SCOPE(write_cost, OPERATION_TICKS);
    COST_IO_SCOPE(io_cost, kind == KERNEL_OPEN_FILE_KIND_REGULAR ? 0 : 3);
    COST_IO_ADD(0, 1); COST_IO_ADD(1, count);
    if (description->device && description->device->discard_writes)
        return discard_device_write(description,options.flags,count,linux_result);
    enum kernel_files_status status=non_socket_write_request(files,mm,description,
        iov,iov_count,count,positioned,requested_offset,linux_result,borrowed,&options);
    return status;
}

enum kernel_files_status kernel_files_socket_iov_io(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **owner, struct kernel_socket *socket,
    const struct kernel_uaccess_iovec *iov, size_t iov_count, uint64_t count,
    uint32_t flags, int writing, struct kernel_socket_address *peer,
    uint32_t *message_size, int64_t *linux_result, struct kernel_socket_message *socket_message)
{
    if (!kernel_files_is_live(files) || mm == 0 || owner == 0 || *owner == 0 ||
        socket == 0 || linux_result == 0)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (BOAROS_LOCK_DEBUG && kernel_open_file_socket(*owner) != socket) __builtin_trap();
    if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
    if (writing) {
        KERNEL_FILES_NOTE(files, write_calls, 1);
        enum kernel_files_status status = write_socket_pinned(files, mm, *owner, socket,
            iov, iov_count, count, flags, linux_result, socket_message);
        if (status == KERNEL_FILES_STATUS_OK) {
            if (*linux_result >= 0) KERNEL_FILES_NOTE(files, bytes_written, (uint64_t)*linux_result);
            else KERNEL_FILES_NOTE(files, write_failures, 1);
        }
        return status;
    }
    KERNEL_FILES_NOTE(files, read_calls, 1);
    return read_socket_pinned(files, mm, owner, socket, iov, iov_count, count, 0,
        linux_result, flags, peer, message_size, socket_message);
}
enum kernel_files_status kernel_files_socket_io(
    struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **owner, struct kernel_socket *socket, uint64_t user_buffer,
    uint64_t count, uint32_t flags, int writing, int64_t *linux_result)
{
    const struct kernel_uaccess_iovec iov = {user_buffer, count};
    return kernel_files_socket_iov_io(files, mm, owner, socket, &iov, 1, count, flags,
        writing, 0, 0, linux_result, NULL);
}

static void account_write(struct kernel_files *files, int64_t result)
{
    if (result >= 0) {
        KERNEL_FILES_NOTE(files, bytes_written, (uint64_t)result);
    } else {
        KERNEL_FILES_NOTE(files, write_failures, 1);
    }
}

#if BOAROS_MAX_CPUS == 1
static bool small_cached_write(const struct kernel_open_file_description *file,uint64_t count)
{
    return count && (count<=1024U || count==4096U) &&
        file->kind==KERNEL_OPEN_FILE_KIND_REGULAR && !file->block && !file->device;
}

static bool try_cached_pwrite(struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description *file,uint64_t buffer,uint64_t count,
    uint32_t flags,uint64_t offset)
{
    if (flags&(KERNEL_FILES_O_APPEND|KERNEL_FILES_O_DIRECT|KERNEL_FILES_O_DSYNC|KERNEL_FILES_O_SYNC))
        return false;
    struct kernel_task *task=arch_current_thread_get();
    uint64_t limit=task && task->arch.user_mode==1U && task->limits ?
        __atomic_load_n(&task->limits->values[KERNEL_RLIMIT_FSIZE].current,__ATOMIC_RELAXED) :
        kernel_task_current_fsize_limit();
    bool wrote,notify_dirty=false;
    struct kernel_page_cache *dirty_cache;
    struct kernel_vfs_node *dirty_node;
    {
        KERNEL_IRQ_SCOPE(irq);
        wrote=kernel_vfs_try_write_cached_user_irqs_off(&file->file,mm,buffer,count,
            &offset,limit,&notify_dirty,&dirty_cache,&dirty_node);
    }
    if (!wrote) return false;
    if (notify_dirty) kernel_page_cache_notify_dirty_node(dirty_cache,dirty_node);
    kernel_vfs_notify_file(&file->file,VFS_NOTIFY_MODIFY);
    KERNEL_FILES_NOTE(files,write_chunks,1);
    KERNEL_FILES_NOTE(files,bytes_written,count);
    return true;
}
#else
static size_t try_cached_write_smp(struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description *file, uint64_t buffer, size_t count,
    uint32_t flags, uint64_t *offset_in_out, enum kernel_cache_write_mode mode)
{
    if (flags & (KERNEL_FILES_O_APPEND | KERNEL_FILES_O_DIRECT |
                 KERNEL_FILES_O_DSYNC | KERNEL_FILES_O_SYNC))
        return 0;
    struct kernel_task *task = arch_current_thread_get();
    uint64_t limit = task && task->arch.user_mode == 1U && task->limits ?
        __atomic_load_n(&task->limits->values[KERNEL_RLIMIT_FSIZE].current, __ATOMIC_RELAXED) :
        kernel_task_current_fsize_limit();
    bool notify_dirty = false;
    struct kernel_page_cache *dirty_cache = NULL;
    struct kernel_vfs_node *dirty_node = NULL;
    size_t written = kernel_vfs_try_write_cached_user_smp(&file->file, mm, buffer, count,
        offset_in_out, limit, &notify_dirty, &dirty_cache, &dirty_node, mode);
    if (!written) return 0;
    if (__builtin_expect(notify_dirty, 0))
        kernel_page_cache_notify_dirty_node(dirty_cache, dirty_node);
    kernel_vfs_notify_file(&file->file, VFS_NOTIFY_MODIFY);
    KERNEL_FILES_NOTE(files, write_chunks, mode==CACHE_WRITE_WORKER ?
        1+(written-1)/KERNEL_PAGE_CACHE_WORKER_COPY : 1);
    KERNEL_FILES_NOTE(files, bytes_written, written);
    return written;
}
#endif

enum kernel_files_status kernel_files_write(
    struct kernel_files *files, struct kernel_mm *mm, int64_t fd,
    uint64_t user_buffer, uint64_t count, int64_t *linux_result)
{
    user_buffer = kernel_user_buffer_address(user_buffer);
    struct kernel_uaccess_iovec iov = {user_buffer, count};
    struct kernel_open_file_description *description = 0;
    enum kernel_files_status status;
    bool borrowed;

    if (__builtin_expect((((uint64_t)(!kernel_files_is_live(files)) |
                           (uint64_t)(mm == 0) |
                           (uint64_t)(linux_result == 0)) != 0U), 0)) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_FILES_NOTE(files, write_calls, 1);
    status = scalar_data_file(files, fd, &description, linux_result, &borrowed);
    if (__builtin_expect(status != KERNEL_FILES_STATUS_OK, 0)) return status;
    if (__builtin_expect(*linux_result != 0, 0)) {
        *linux_result = -KERNEL_EBADF;
        account_write(files, *linux_result);
        return KERNEL_FILES_STATUS_OK;
    }
    if (description->kind == KERNEL_OPEN_FILE_KIND_PIPE) {
        uint32_t flags = __atomic_load_n(&description->open_flags,__ATOMIC_RELAXED);
        if (!(flags & 3U)) {
            *linux_result = -KERNEL_EBADF;
        } else if (kernel_user_range_check(user_buffer,(size_t)count) ||
                   scalar_empty_range_fault(user_buffer,count)) {
            *linux_result = -KERNEL_EFAULT;
        } else {
            if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
            iov.length = count;
            status = write_pipe(mm,description,&iov,1U,count,flags,0,linux_result);
        }
        if (!status) account_write(files,*linux_result);
        return scalar_data_done(files,&description,status,borrowed);
    }
    if (description->kind == KERNEL_OPEN_FILE_KIND_SOCKET) {
        uint32_t open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        if ((open_flags & 3U) != 2U) {
            *linux_result = -KERNEL_EBADF;
        } else if (kernel_user_range_check(user_buffer, (size_t)count) != KERNEL_UACCESS_STATUS_OK ||
                   scalar_empty_range_fault(user_buffer, count)) {
            *linux_result = -KERNEL_EFAULT;
        } else {
            if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
            iov.length = count;
            status = write_socket_pinned(files, mm, description, description->socket,
                &iov, 1U, count, (open_flags & KERNEL_FILES_O_NONBLOCK) ? KERNEL_SOCKET_MSG_DONTWAIT : 0U,
                linux_result, NULL);
        }
        if (status == KERNEL_FILES_STATUS_OK) account_write(files, *linux_result);
        return scalar_data_done(files, &description, status, borrowed);
    }
#if BOAROS_MAX_CPUS == 1
    uint64_t fast_skip = (uint64_t)(count - 1U >= KERNEL_PAGE_CACHE_SHORT_WRITE &&
                                  !(BOAROS_PAGE_SIZE > 4096U && count == 4096U)) |
                         (uint64_t)(description->kind != KERNEL_OPEN_FILE_KIND_REGULAR) |
                         (uint64_t)(description->block != NULL) |
                         (uint64_t)(description->device != NULL);
    if (__builtin_expect(fast_skip == 0U, 1)) {
        uint32_t open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        uint32_t access = open_flags & 3U;
        if (__builtin_expect((access - 1U) > 1U, 0)) {
            *linux_result = -KERNEL_EBADF;
            account_write(files, *linux_result);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(user_buffer > ARCH_MMU_USER_LIMIT - count, 0) &&
            kernel_user_range_check(user_buffer, count)) {
            *linux_result = -KERNEL_EFAULT;
            account_write(files, *linux_result);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect((open_flags & (KERNEL_FILES_O_APPEND | KERNEL_FILES_O_DIRECT |
                                            KERNEL_FILES_O_DSYNC | KERNEL_FILES_O_SYNC)) == 0U, 1)) {
            struct kernel_task *task = arch_current_thread_get();
            uint64_t fsize_limit;
            if (__builtin_expect(task != NULL &&
                                 (((uint64_t)(task->arch.user_mode != 1U) |
                                   (uint64_t)(task->limits == NULL)) == 0U), 1))
                fsize_limit = __atomic_load_n(&task->limits->values[KERNEL_RLIMIT_FSIZE].current, __ATOMIC_RELAXED);
            else
                fsize_limit = kernel_task_current_fsize_limit();
            bool wrote = false, notify_dirty = false;
            struct kernel_page_cache *dirty_cache = NULL;
            struct kernel_vfs_node *dirty_node = NULL;
            {
                KERNEL_IRQ_SCOPE(irq);
                if (__builtin_expect(!kernel_rwlock_busy_locked(&description->offset_lock.lock, 1), 1)) {
                    wrote = kernel_vfs_try_write_cached_user_irqs_off(&description->file, mm,
                        user_buffer, (size_t)count, &description->offset, fsize_limit,
                        &notify_dirty, &dirty_cache, &dirty_node);
                }
            }
            if (__builtin_expect(wrote, 1)) {
                if (__builtin_expect(notify_dirty, 0))
                    kernel_page_cache_notify_dirty_node(dirty_cache, dirty_node);
                kernel_vfs_notify_file(&description->file, VFS_NOTIFY_MODIFY);
                KERNEL_FILES_NOTE(files, write_chunks, 1);
                KERNEL_FILES_NOTE(files, bytes_written, count);
                *linux_result = (int64_t)count;
                return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
            }
        }
    }
#else
    if (__builtin_expect(borrowed && count > 0U && count <= 4096U &&
            description->kind == KERNEL_OPEN_FILE_KIND_REGULAR &&
            !description->block && !description->device, 1)) {
        uint32_t open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        uint32_t access = open_flags & 3U;
        if (__builtin_expect((access - 1U) > 1U, 0)) {
            *linux_result = -KERNEL_EBADF;
            account_write(files, *linux_result);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(user_buffer > ARCH_MMU_USER_LIMIT - count, 0) &&
            kernel_user_range_check(user_buffer, count)) {
            *linux_result = -KERNEL_EFAULT;
            account_write(files, *linux_result);
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        /* pidfd_getfd() can share this description during the write. */
        KERNEL_LOCK_SCOPE(position);
        kernel_mutex_lock(&description->offset_lock, &position);
        uint64_t pos = description->offset;
        size_t fast = try_cached_write_smp(files, mm, description, user_buffer,
            (size_t)count, open_flags, &pos, CACHE_WRITE_LOCK);
        if (__builtin_expect(fast == count, 1)) {
            description->offset = pos;
            *linux_result = (int64_t)fast;
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(fast != 0U, 0)) {
            description->offset = pos;
            iov.base += fast;
            iov.length -= fast;
        }
        int64_t tail = 0;
#if ARCH_UACCESS_NATIVE && BOAROS_USER_SMP
        /* This descriptor and its position are already qualified for a
         * regular write. Synchronous writes still use the common finish. */
        struct write_options options = {.flags = kernel_open_file_flags(description)};
        if (!(options.flags & KERNEL_FILES_O_DSYNC) &&
            !kernel_vfs_file_mount_synchronous(&description->file)) {
            uint64_t accepted_end = 0;
            COST_SCOPE(write_cost, OPERATION_TICKS);
            COST_IO_SCOPE(io_cost, 0);
            COST_IO_ADD(0, 1); COST_IO_ADD(1, count - fast);
            status = regular_write_request(files, mm, description, &iov, 1U, count - fast,
                0, 0U, &tail, &accepted_end, &options);
            if (!status && tail > 0) COST_IO_ADD(2, (uint64_t)tail);
        } else
#endif
        status = write_request(files, mm, description, &iov, 1U, count - fast,
            0, 0U, &tail, 0U, &position, NULL, 0);
        *linux_result = fast && tail < 0 ? (int64_t)fast : (int64_t)fast + tail;
        if (status == KERNEL_FILES_STATUS_OK && (!fast || tail > 0)) account_write(files, tail);
        return scalar_data_done(files, &description, status, borrowed);
    }
#endif
    if(description->kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        *linux_result=kernel_open_file_writable(description)?-KERNEL_EINVAL:-KERNEL_EBADF;
        account_write(files,*linux_result);
        return scalar_data_done(files,&description,KERNEL_FILES_STATUS_OK,borrowed);
    }
    if (kernel_open_file_kind(description) == KERNEL_OPEN_FILE_KIND_EPOLL ||
        description->kind==KERNEL_OPEN_FILE_KIND_PIDFD ||
        description->kind==KERNEL_OPEN_FILE_KIND_TIMERFD || description->kind==KERNEL_OPEN_FILE_KIND_SIGNALFD) {
        *linux_result = -KERNEL_EINVAL;
        account_write(files, *linux_result);
        return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
    }
    if (!kernel_files_description_writable(description)) {
        *linux_result = -KERNEL_EBADF;
        account_write(files, *linux_result);
        return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
    }
    /* Validate the original range before clipping; rejection cannot accept data. */
    if (kernel_user_range_check(user_buffer, (size_t)count) !=
            KERNEL_UACCESS_STATUS_OK ||
        scalar_empty_range_fault(user_buffer, count)) {
        *linux_result = -KERNEL_EFAULT;
        account_write(files, *linux_result);
        return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
    }
    if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
    iov.length = count;
    if (description->device && description->device->discard_writes) {
        COST_SCOPE(write_cost, OPERATION_TICKS);
        COST_IO_SCOPE(io_cost, 3);
        COST_IO_ADD(0,1); COST_IO_ADD(1,count);
        status=discard_device_write(description,kernel_open_file_flags(description),count,linux_result);
    } else if (description->device && description->device->writev) {
        status = description->device->writev(description->device_instance,
            kernel_task_current(), files, &description, 0, mm, &iov, 1U,
            count, kernel_open_file_flags(description), linux_result);
    } else status = write_request(files, mm, description, &iov, 1U, count,
                           0, 0U, linux_result, 0U,NULL, NULL,0);
    if (status == KERNEL_FILES_STATUS_OK) {
        account_write(files, *linux_result);
    }
    return scalar_data_done(files, &description, status, borrowed);
}

enum kernel_files_status kernel_files_pwrite(
    struct kernel_files *files, struct kernel_mm *mm, int64_t fd,
    uint64_t user_buffer, uint64_t count, int64_t offset,
    int64_t *linux_result)
{
    user_buffer = kernel_user_buffer_address(user_buffer);
    struct kernel_uaccess_iovec iov = {user_buffer, count};
    struct kernel_open_file_description *description = 0;
    enum kernel_files_status status;
    enum kernel_open_file_kind kind;
    bool borrowed;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_NOTE(files, write_calls, 1);
    status = scalar_data_file(files, fd, &description, linux_result, &borrowed);
    if (status != KERNEL_FILES_STATUS_OK) return status;
    if (*linux_result != 0) {
        *linux_result = -KERNEL_EBADF;
        account_write(files, *linux_result);
        return KERNEL_FILES_STATUS_OK;
    }
    kind = description->kind;
    bool regular = kind == KERNEL_OPEN_FILE_KIND_REGULAR && !description->block && !description->device;
    uint32_t open_flags = 0;
    if (__builtin_expect(regular, 1)) {
        /* The slot or pin owns this live description. Use the same flags
         * for the access check and the resident write decision. */
        open_flags = __atomic_load_n(&description->open_flags, __ATOMIC_RELAXED);
        if (((open_flags & 3U) - 1U) > 1U) *linux_result = -KERNEL_EBADF;
        else if (offset < 0) *linux_result = -KERNEL_EINVAL;
    } else if(kind==KERNEL_OPEN_FILE_KIND_MQUEUE)
        *linux_result=kernel_open_file_writable(description)?-KERNEL_EINVAL:-KERNEL_EBADF;
    else if (kind == KERNEL_OPEN_FILE_KIND_PIDFD)
        *linux_result = -KERNEL_EINVAL;
    else if (kind == KERNEL_OPEN_FILE_KIND_EPOLL ||
        kind == KERNEL_OPEN_FILE_KIND_EVENTFD || kind == KERNEL_OPEN_FILE_KIND_TIMERFD || kind == KERNEL_OPEN_FILE_KIND_SIGNALFD ||
        kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
        kind == KERNEL_OPEN_FILE_KIND_PIPE ||
        (description->device && !description->device->positioned))
        *linux_result = -KERNEL_ESPIPE;
    else if (!kernel_files_description_writable(description))
        *linux_result = -KERNEL_EBADF;
    else if (offset < 0)
        *linux_result = -KERNEL_EINVAL;
    else if (kind == KERNEL_OPEN_FILE_KIND_DIRECTORY)
        *linux_result = -KERNEL_EISDIR;
    else
        *linux_result = 0;
    if (*linux_result != 0) {
        account_write(files, *linux_result);
        return scalar_data_done(files, &description,
                                KERNEL_FILES_STATUS_OK, borrowed);
    }
    if (__builtin_expect(count > ARCH_MMU_USER_LIMIT ||
            user_buffer > ARCH_MMU_USER_LIMIT - count, 0) &&
        (kernel_user_range_check(user_buffer, (size_t)count) ||
         scalar_empty_range_fault(user_buffer, count))) {
        *linux_result = -KERNEL_EFAULT;
        account_write(files, *linux_result);
        return scalar_data_done(files, &description,
                                KERNEL_FILES_STATUS_OK, borrowed);
    }
    if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
    iov.length = count;
#if BOAROS_MAX_CPUS == 1
    if (small_cached_write(description,count) && try_cached_pwrite(files,mm,description,
            user_buffer,count,open_flags,(uint64_t)offset)) {
        *linux_result=(int64_t)count;
        return scalar_data_done(files,&description,KERNEL_FILES_STATUS_OK,borrowed);
    }
#else
#if defined(__loongarch__) && BOAROS_USER_SMP
    bool resident = count > 0 &&
        count <= BOAROS_PAGE_SIZE * KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES;
#else
    bool resident = count > 0 && count <= 4096U;
#endif
    if (__builtin_expect(resident && regular, 1)) {
        uint64_t pos = (uint64_t)offset;
        size_t fast = try_cached_write_smp(files, mm, description, user_buffer,
            (size_t)count, open_flags, &pos, CACHE_WRITE_LOCK);
        if (__builtin_expect(fast == count, 1)) {
            *linux_result = (int64_t)fast;
            return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
        }
        if (__builtin_expect(fast != 0U, 0)) {
            iov.base = user_buffer + fast;
            iov.length = count - fast;
            int64_t tail = 0;
            status = write_request(files, mm, description, &iov, 1U, count - fast,
                1, pos, &tail, 0U, NULL, NULL, 0);
            *linux_result = tail > 0 ? (int64_t)fast + tail : (int64_t)fast;
            if (status == KERNEL_FILES_STATUS_OK && tail > 0) account_write(files, tail);
            return scalar_data_done(files, &description, status, borrowed);
        }
    }
#endif
    status = write_request(files, mm, description, &iov, 1U, count,
                           1, (uint64_t)offset, linux_result, 0U,NULL, NULL,0);
    if (status == KERNEL_FILES_STATUS_OK) account_write(files, *linux_result);
    return scalar_data_done(files, &description, status, borrowed);
}

/* All vectors have been imported and range checked. Empty entries need not
 * be adjacent. Keep direct I/O segment boundaries and the original snapshot
 * for paths that need to fault, sleep or handle a non-contiguous source. */
static bool resident_vector_span(const struct kernel_uaccess_iov_snapshot *snapshot,
    uint64_t *address)
{
    uint64_t first=0, length=0;
    for (size_t i=0;i<snapshot->count;i++) {
        const struct kernel_uaccess_iovec *v=&snapshot->view[i];
        if (!v->length) continue;
        if (!length) first=v->base;
        else if (v->base!=first+length) return false;
        length+=v->length;
    }
    *address=first;
    return length && length<=BOAROS_PAGE_SIZE-(first&BOAROS_PAGE_MASK);
}

static enum kernel_files_status writev_request(
    struct kernel_files *files, struct kernel_mm *mm, int64_t fd,
    uint64_t user_iov, uint64_t iovcnt, int positioned, int64_t offset,
    uint32_t flags,int64_t *linux_result)
{
    KERNEL_LOCK_SCOPE(offset_guard);
    struct kernel_uaccess_iov_snapshot snapshot;
    /* The importer sets count, view and total, and overwrites every used
     * vector. Only the cleanup owner is read on a pre-import failure. */
    snapshot.allocation = NULL;
    struct kernel_open_file_description *description = 0;
    enum kernel_files_status status = KERNEL_FILES_STATUS_OK;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_FILES_NOTE(files, write_calls, 1);
    status = kernel_files_pin_data(files, fd, &description, linux_result);
    if (status != KERNEL_FILES_STATUS_OK) {
        return status;
    }
    if (*linux_result != 0) {
        *linux_result = -KERNEL_EBADF;
        account_write(files, *linux_result);
        return KERNEL_FILES_STATUS_OK;
    }
    const enum kernel_open_file_kind kind = description->kind;
    KERNEL_SERVICE_SCOPE_IF(service, kind != KERNEL_OPEN_FILE_KIND_REGULAR &&
        !(description->device && (description->device->stateless_io ||
          (!positioned && kind == KERNEL_OPEN_FILE_KIND_CONSOLE && description->device->writev))) &&
        kind != KERNEL_OPEN_FILE_KIND_SOCKET && kind != KERNEL_OPEN_FILE_KIND_PIPE &&
        kind != KERNEL_OPEN_FILE_KIND_EVENTFD && kind != KERNEL_OPEN_FILE_KIND_TIMERFD &&
        kind != KERNEL_OPEN_FILE_KIND_SIGNALFD && kind != KERNEL_OPEN_FILE_KIND_MQUEUE);
    if(description->kind==KERNEL_OPEN_FILE_KIND_MQUEUE){
        *linux_result=kernel_open_file_writable(description)?-KERNEL_EINVAL:-KERNEL_EBADF;
        account_write(files,*linux_result);
        return kernel_files_release_io(files,&description,KERNEL_FILES_STATUS_OK);
    }
    if (kind == KERNEL_OPEN_FILE_KIND_EPOLL ||
        description->kind==KERNEL_OPEN_FILE_KIND_PIDFD ||
        description->kind==KERNEL_OPEN_FILE_KIND_TIMERFD || description->kind==KERNEL_OPEN_FILE_KIND_SIGNALFD) {
        *linux_result = positioned && description->kind!=KERNEL_OPEN_FILE_KIND_PIDFD
            ? -KERNEL_ESPIPE : -KERNEL_EINVAL;
        account_write(files, *linux_result);
        return kernel_files_release_io(files, &description,
                                      KERNEL_FILES_STATUS_OK);
    }
    if (positioned && ((description->device && !description->device->positioned) ||
        (kind == KERNEL_OPEN_FILE_KIND_EVENTFD || kind == KERNEL_OPEN_FILE_KIND_TIMERFD || kind == KERNEL_OPEN_FILE_KIND_SIGNALFD) ||
        kind == KERNEL_OPEN_FILE_KIND_PIPE ||
        kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
        (description->kind == KERNEL_OPEN_FILE_KIND_GENERATED &&
         kernel_vfs_file_control_prefix(&description->file) &&
         !(kernel_vfs_file_control_prefix(&description->file) & KERNEL_VFS_CONTROL_PREFIX_POSITIONED)))) {
        *linux_result = -KERNEL_ESPIPE;
        goto out;
    }
    if (!kernel_files_description_writable(description)) {
        *linux_result = -KERNEL_EBADF;
        account_write(files, *linux_result);
        return kernel_files_release_io(files, &description,
                                      KERNEL_FILES_STATUS_OK);
    }
    if (iovcnt > 1024U) {
        *linux_result = -KERNEL_EINVAL;
        goto out;
    }
    status=kernel_uaccess_iov_import(&snapshot,files->heap,mm,user_iov,iovcnt,linux_result);
    if (status) goto out;
    if (*linux_result) goto out;
    if (!snapshot.total) { *linux_result=0;goto out; }
    if (kind==KERNEL_OPEN_FILE_KIND_SOCKET && !flags) {
        status=write_socket_pinned(files,mm,description,description->socket,snapshot.view,
            snapshot.count,snapshot.total,0,linux_result,NULL);
        goto out;
    }
    if (!positioned && (description->kind==KERNEL_OPEN_FILE_KIND_REGULAR ||
        description->kind==KERNEL_OPEN_FILE_KIND_GENERATED))
        kernel_mutex_lock(&description->offset_lock,&offset_guard);
    uint64_t position=positioned?(uint64_t)offset:kernel_open_file_offset(description);
    *linux_result=vector_request_error(description,position,snapshot.total,flags,false);
    if (*linux_result) goto out;
    uint64_t source;
    if (!flags && description->kind==KERNEL_OPEN_FILE_KIND_REGULAR &&
        !description->block && !description->device && snapshot.total<=4096 &&
        resident_vector_span(&snapshot,&source)) {
        uint32_t open_flags=kernel_open_file_flags(description);
        size_t written=0;
#if BOAROS_MAX_CPUS == 1
        struct kernel_vfs_node *node=kernel_open_file_node(description);
        if (node && small_cached_write(description,snapshot.total) &&
            !kernel_file_mapping_has_mappings(node) &&
            try_cached_pwrite(files,mm,description,source,snapshot.total,open_flags,position)) {
            written=snapshot.total;
            position+=written;
        }
#else
        written=try_cached_write_smp(files,mm,description,source,snapshot.total,
            open_flags,&position,CACHE_WRITE_LOCK);
#endif
        if (written) {
            if (!positioned) description->offset=position;
            *linux_result=(int64_t)written;
            /* The resident helper already charged the copied prefix. */
            if (offset_guard.lock) kernel_lock_release(&offset_guard);
            kernel_uaccess_iov_cleanup(&snapshot,files->heap);
            return kernel_files_release_io(files,&description,status);
        }
    }
    if (!positioned && description->device && description->device->writev) {
        status = description->device->writev(description->device_instance,
            kernel_task_current(), files, &description,
            &snapshot.allocation, mm, snapshot.view, snapshot.count,
            snapshot.total, kernel_open_file_flags(description), linux_result);
    } else status = write_request(files, mm, description, snapshot.view, snapshot.count, snapshot.total,
                           positioned, (uint64_t)offset, linux_result, 0U,offset_guard.lock?&offset_guard:NULL, NULL,flags);
out:
    if (offset_guard.lock) kernel_lock_release(&offset_guard);
    kernel_uaccess_iov_cleanup(&snapshot,files->heap);
    if (status == KERNEL_FILES_STATUS_OK) {
        account_write(files, *linux_result);
    }
    return kernel_files_release_io(files, &description, status);
}

enum kernel_files_status kernel_files_writev(struct kernel_files *files,
    struct kernel_mm *mm, int64_t fd, uint64_t user_iov, uint64_t iovcnt,
    int64_t *linux_result)
{
    return writev_request(files, mm, fd, user_iov, iovcnt, 0, 0, 0, linux_result);
}

enum kernel_files_status kernel_files_pwritev(struct kernel_files *files,
    struct kernel_mm *mm, int64_t fd, uint64_t user_iov, uint64_t iovcnt,
    int64_t offset, int64_t *linux_result)
{
    return writev_request(files, mm, fd, user_iov, iovcnt, 1, offset, 0, linux_result);
}

enum kernel_files_status kernel_files_pwritev2(struct kernel_files *files,struct kernel_mm *mm,
    int64_t fd,uint64_t iov,uint64_t count,int64_t offset,uint32_t flags,int64_t *result)
{ return writev_request(files,mm,fd,iov,count,offset!=-1,offset,flags,result); }

int64_t kernel_files_aio_sync(struct kernel_open_file_description *file,int data_only)
{
    int64_t result;
    if (sync_pinned(file,data_only,&result,NULL)) __builtin_trap();
    return result;
}

int64_t kernel_files_fsync_range_owned(struct kernel_open_file_description *file,
    uint64_t start, uint64_t end, int data_only)
{
    if (kernel_open_file_kind(file) == KERNEL_OPEN_FILE_KIND_BLOCK)
        return kernel_block_file_sync(file);
    if (kernel_open_file_kind(file) != KERNEL_OPEN_FILE_KIND_REGULAR &&
        kernel_open_file_kind(file) != KERNEL_OPEN_FILE_KIND_DIRECTORY)
        return -KERNEL_EINVAL;
    return kernel_vfs_sync_range_borrowing(&file->file, start, end, data_only,
        &file->observed_writeback_error, NULL);
}

/* Keep the memory used by a single deferred transfer bounded. Larger
 * requests keep the existing streaming implementation. No user-page pin or
 * page-cache writer may survive into direct_transfer's mapping revocation. */
#define AIO_DIRECT_BYTES (64U * 1024U)
struct aio_destination_page {
    uint64_t owner;
    unsigned order;
    void *address;
    size_t length;
};
struct kernel_aio_direct {
    struct kernel_heap *heap;
    struct kernel_mm_record *destination;
    uint64_t offset;
    size_t size;
    unsigned pages;
    uint16_t writing, ioprio;
    void *staging;
    struct aio_destination_page spans[];
};

void kernel_files_aio_direct_free(struct kernel_aio_direct *direct)
{
    for (unsigned i=0;i<direct->pages;i++) {
        struct aio_destination_page *span=&direct->spans[i];
        if (physical_page_release_order(direct->heap->page_allocator,span->owner,span->order))
            __builtin_trap();
    }
    if (direct->destination) kernel_mm_aio_destination_end(direct->destination);
    if (direct->staging) kernel_heap_release(direct->heap,direct->staging);
    kernel_heap_release(direct->heap,direct);
}

static int capture_destination(struct kernel_aio_direct *direct,struct kernel_mm *mm,
    uint64_t address,size_t length)
{
    struct kernel_mm_user_pin pin={0};
    enum kernel_mm_status status=kernel_mm_pin_user_page(mm,address,KERNEL_MM_WRITE,&pin);
    if (status==KERNEL_MM_STATUS_NOT_MAPPED || status==KERNEL_MM_STATUS_ACCESS)
        status=kernel_mm_resolve_user_pin(mm,address,KERNEL_MM_WRITE,&pin);
    if (status) return 0;
    /* A later partial edit can demote an anonymous THP and move the
     * unchanged destination bytes to base pages. Use normal user copying. */
    int captured=!pin.cache_write.entry &&
        (!pin.order || !physical_page_is_thp(mm->allocator,pin.owner_address));
    if (captured) {
        if (physical_page_acquire_order(mm->allocator,pin.owner_address,pin.order)) __builtin_trap();
        direct->spans[direct->pages++]=(struct aio_destination_page){
            .owner=pin.owner_address,.order=pin.order,
            .address=(char *)pin.page+(address&BOAROS_PAGE_MASK),.length=length};
    }
    kernel_mm_unpin_user_page(&pin);
    return captured;
}

static struct kernel_aio_direct *prepare_direct(struct kernel_open_file_description *file,
    struct kernel_mm *mm,const struct kernel_uaccess_iovec *iov,size_t elements,
    uint64_t count,uint64_t offset,int writing,uint32_t flags)
{
    size_t alignment=kernel_vfs_direct_alignment(&file->file);
    if (!count || count>AIO_DIRECT_BYTES || !alignment || offset%alignment || flags ||
        (writing && ((kernel_open_file_flags(file)&(KERNEL_FILES_O_APPEND|KERNEL_FILES_O_DSYNC)) ||
        kernel_task_current_fsize_limit()!=UINT64_MAX))) return NULL;
    size_t spans=0;
    for (size_t i=0;i<elements;i++) {
        if (iov[i].base%alignment || iov[i].length%alignment) return NULL;
        if (iov[i].length) spans+=1+((iov[i].base&BOAROS_PAGE_MASK)+iov[i].length-1)/BOAROS_PAGE_SIZE;
    }
    struct kernel_aio_direct *direct=NULL;
    size_t size=sizeof(*direct)+(writing?0:spans)*sizeof(struct aio_destination_page);
    if (kernel_heap_allocate_zeroed(file->heap,1,size,(void **)&direct)) return NULL;
    direct->heap=file->heap; direct->size=count; direct->offset=offset; direct->writing=writing;
    if ((writing || spans>1) && kernel_heap_allocate(file->heap,count,&direct->staging)) goto fail;
    if (writing) {
        size_t offset_in_buffer=0;
        for (size_t i=0;i<elements;i++) {
            size_t copied=0;
            if (kernel_copy_from_user(mm,(char *)direct->staging+offset_in_buffer,iov[i].base,
                    iov[i].length,&copied) || copied!=iov[i].length) goto fail;
            offset_in_buffer+=copied;
        }
    } else {
        if (!kernel_mm_aio_destination_begin(mm)) goto fail;
        direct->destination=mm->record;
        for (size_t i=0;i<elements;i++) {
            uint64_t address=iov[i].base,left=iov[i].length;
            while (left) {
                size_t length=BOAROS_PAGE_SIZE-(address&BOAROS_PAGE_MASK);
                if (length>left) length=left;
                if (!capture_destination(direct,mm,address,length)) goto fail;
                address+=length; left-=length;
            }
        }
    }
    return direct;
fail:
    kernel_files_aio_direct_free(direct);
    return NULL;
}

int64_t kernel_files_aio_direct_run(struct kernel_open_file_description *file,
    struct kernel_aio_direct *direct)
{
    size_t done=0;
    int error;
    if (direct->writing) {
        KERNEL_LOCK_SCOPE(operation);
        kernel_vfs_file_write_lock(&file->file,&operation);
        error=kernel_vfs_aio_direct_write(&file->file,direct->offset,direct->staging,
            direct->size,&done,&operation);
        kernel_lock_scope_release(&operation);
        if (done && kernel_vfs_file_mount_synchronous(&file->file)) {
            int synced=kernel_vfs_sync_range_borrowing(&file->file,direct->offset,
                direct->offset+done,0,&file->observed_writeback_error,NULL);
            if (synced) return synced;
        }
    } else {
        kernel_vfs_file_accessed(&file->file,kernel_open_file_flags(file));
        void *data=direct->staging?direct->staging:direct->spans[0].address;
        error=kernel_vfs_direct_pread_ioprio(&file->file,direct->offset,data,direct->size,&done,
            direct->ioprio);
        if (direct->staging) {
            size_t copied=0;
            for (unsigned i=0;copied<done;i++) {
                size_t n=direct->spans[i].length;
                if (n>done-copied) n=done-copied;
                memcpy(direct->spans[i].address,(char *)data+copied,n);
                copied+=n;
            }
        }
        if (done) kernel_vfs_notify_file(&file->file,VFS_NOTIFY_ACCESS);
    }
    return done?(int64_t)done:error;
}

int kernel_files_aio_rw(struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description **owner,unsigned op,uint64_t buf,
    uint64_t count,int64_t offset,uint32_t flags,uint32_t ioprio,int64_t *result,
    struct kernel_aio_direct **deferred)
{
    buf = kernel_user_access_address(buf);
    struct kernel_open_file_description *file=*owner;
    int writing=op==1 || op==8, vector=op==7 || op==8;
    if (writing ? !kernel_files_description_writable(file) : !kernel_open_file_readable(file))
        return -KERNEL_EBADF;
    if (file->kind!=KERNEL_OPEN_FILE_KIND_REGULAR && !file->block) return -KERNEL_EINVAL;
    struct kernel_uaccess_iov_snapshot snapshot={0};
    struct kernel_uaccess_iovec scalar={buf,count};
    const struct kernel_uaccess_iovec *iov=&scalar;
    size_t elements=1;
    int error=0;
    if (vector) {
        if (count>1024) return -KERNEL_EINVAL;
        int64_t imported=0;
        if (kernel_uaccess_iov_import(&snapshot,files->heap,mm,buf,count,&imported)) __builtin_trap();
        if (imported) {error=(int)imported;goto out;}
        iov=snapshot.view; elements=snapshot.count; count=snapshot.total;
    } else {
        if (count>KERNEL_FILES_MAX_RW_COUNT) count=KERNEL_FILES_MAX_RW_COUNT;
        if (kernel_user_range_check(buf,count) || scalar_empty_range_fault(buf,count)) return -KERNEL_EFAULT;
        scalar.length=count;
    }
    if (offset<0 || count>(uint64_t)(INT64_MAX-offset)) {error=-KERNEL_EINVAL;goto out;}
    error=vector_request_error(file,(uint64_t)offset,count,flags,false);
    if (error) goto out;
    if (count && !writing && file->file.notify_access_perm) {
        error = kernel_vfs_fanotify_permission(&file->file, VFS_NOTIFY_ACCESS_PERM, NULL);
        if (error) goto out;
    }
    *result=0;
    if (file->kind==KERNEL_OPEN_FILE_KIND_REGULAR && (kernel_open_file_flags(file)&KERNEL_FILES_O_DIRECT)) {
        *deferred=prepare_direct(file,mm,iov,elements,count,(uint64_t)offset,writing,flags);
        if (*deferred) {
            struct kernel_vfs_node *node=kernel_vfs_file_node(&file->file);
            /* Only the deferred direct-read backend consumes this. Resolve
             * CLASS_NONE on the submitting task before publishing to AIO. */
            if (ioprio && !writing && node->instance->ops->direct_io)
                (*deferred)->ioprio=ioprio==KERNEL_AIO_INHERIT_IOPRIO?
                    kernel_ioprio_effective(kernel_task_current()):(uint16_t)ioprio;
            goto out;
        }
    }
    if (count && writing) {
        if (write_request(files,mm,file,iov,elements,count,1,(uint64_t)offset,result,
                0,NULL,NULL,flags)) __builtin_trap();
        account_write(files,*result);
    } else if (count) {
        enum positioned_read_mode mode = vector ? POSITIONED_READ_VECTOR : POSITIONED_READ_AIO_SCALAR;
        if (pread_iov_pinned(files, mm, owner, iov, elements, count, offset, mode, result)) __builtin_trap();
        if (*result>0 && *owner) kernel_vfs_notify_file(&file->file,VFS_NOTIFY_ACCESS);
    }
out:
    kernel_uaccess_iov_cleanup(&snapshot,files->heap);
    return error;
}

static enum kernel_files_status lseek_pinned(
    struct kernel_open_file_description *description, int64_t offset,
    uint64_t whence, int64_t *linux_result,const struct kernel_lock_guard *borrowed)
{
    if (whence >= KERNEL_FILES_SEEK_DATA && kernel_open_file_io_requires_cpu0(description)) {
        if (!regular_caller_ready()) return KERNEL_FILES_STATUS_STATE;
        KERNEL_LOCK_SCOPE(guard);
        kernel_mutex_lock(&description->offset_lock,&guard);
        struct regular_call call={.description=description,.offset=offset,.whence=whence,.result=linux_result,
            .offset_borrow=&guard};
        return regular_dispatch(&call,seek_cpu0);
    }
    const enum kernel_open_file_kind kind = kernel_open_file_kind(description);
    if (kind == KERNEL_OPEN_FILE_KIND_REGULAR && !description->block && !description->device &&
        !borrowed && (whence == KERNEL_FILES_SEEK_SET || whence == KERNEL_FILES_SEEK_CUR) &&
        kernel_open_file_try_seek_regular(description, offset, whence == KERNEL_FILES_SEEK_CUR,
            linux_result)) {
        return KERNEL_FILES_STATUS_OK;
    }
    int64_t current, target;
    KERNEL_LOCK_SCOPE(offset_guard);
    if (!regular_borrows_offset(description,borrowed))
        kernel_mutex_lock(&description->offset_lock, &offset_guard);
    if ((description->device && !description->device->positioned) ||
        kind == KERNEL_OPEN_FILE_KIND_PIPE || kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
        kind == KERNEL_OPEN_FILE_KIND_SECRETMEM || kind == KERNEL_OPEN_FILE_KIND_IO_URING) {
        *linux_result = -KERNEL_ESPIPE;
        return KERNEL_FILES_STATUS_OK;
    }
    if (description->device && description->device->positioned) {
        (void)kernel_open_file_seek(description, 0U);
        *linux_result = 0;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_EPOLL || kind == KERNEL_OPEN_FILE_KIND_EVENTFD ||
        kind == KERNEL_OPEN_FILE_KIND_TIMERFD || kind == KERNEL_OPEN_FILE_KIND_SIGNALFD) {
        *linux_result = (int64_t)kernel_open_file_offset(description);
        return KERNEL_FILES_STATUS_OK;
    }
    int control = kernel_vfs_file_is_control(&description->file, 0);
    if (control && (whence == 3U || whence == 4U)) {
        /* default_llseek treats sysctl i_size (zero) as the EOF hole. */
        if (offset >= 0) {
            *linux_result = -KERNEL_ENXIO;
            return KERNEL_FILES_STATUS_OK;
        }
        if (whence == 4U) offset = 0;
        whence = KERNEL_FILES_SEEK_SET;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_GENERATED && !control && whence == KERNEL_FILES_SEEK_END) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    switch (whence) {
    case KERNEL_FILES_SEEK_SET:
        target = offset;
        break;
    case KERNEL_FILES_SEEK_CUR:
        current = (int64_t)kernel_open_file_offset(description);
        if ((offset > 0 && current > INT64_MAX - offset) ||
            (offset < 0 && current < INT64_MIN - offset)) {
            *linux_result = -KERNEL_EINVAL;
            return KERNEL_FILES_STATUS_OK;
        }
        target = current + offset;
        break;
    case KERNEL_FILES_SEEK_END:
        current = (int64_t)kernel_open_file_size(description);
        if ((offset > 0 && current > INT64_MAX - offset) ||
            (offset < 0 && current < INT64_MIN - offset)) {
            *linux_result = -KERNEL_EINVAL;
            return KERNEL_FILES_STATUS_OK;
        }
        target = current + offset;
        break;
    case KERNEL_FILES_SEEK_DATA:
    case KERNEL_FILES_SEEK_HOLE: {
        if (kind != KERNEL_OPEN_FILE_KIND_REGULAR) {
            *linux_result=-KERNEL_EINVAL;
            return KERNEL_FILES_STATUS_OK;
        }
        uint64_t position;
        int error=kernel_vfs_seek_sparse(&description->file, (uint64_t)offset,
            whence==KERNEL_FILES_SEEK_HOLE, &position);
        if (error) {
            *linux_result=error;
            return KERNEL_FILES_STATUS_OK;
        }
        target=(int64_t)position;
        break;
    }
    default:
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (target < 0 || (description->block && (uint64_t)target > kernel_open_file_size(description))) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_GENERATED && !description->proc_page_stream && !control && target &&
        (uint64_t)target != description->generated_read_offset) {
        kernel_open_file_reset_generated(description);
        int error = kernel_open_file_generate(description);
        if (error) {
            (void)kernel_open_file_seek(description, 0);
            kernel_open_file_reset_generated(description);
            *linux_result = error;
            return KERNEL_FILES_STATUS_OK;
        }
        description->generated_read_offset = (uint64_t)target;
    }
    enum kernel_open_file_status seek = BOAROS_PAGE_CACHE_READAHEAD_PAGES &&
        whence==KERNEL_FILES_SEEK_CUR ?
        kernel_open_file_seek_relative(description,(uint64_t)target) :
        kernel_open_file_seek(description,(uint64_t)target);
    if (seek != KERNEL_OPEN_FILE_STATUS_OK) {
        return KERNEL_FILES_STATUS_STATE;
    }
    if (kind == KERNEL_OPEN_FILE_KIND_GENERATED && target == 0)
        kernel_open_file_reset_generated(description);
    *linux_result = target;
    return KERNEL_FILES_STATUS_OK;
}

static void seek_cpu0(void *argument)
{
    struct regular_call *call=argument;
    call->status=lseek_pinned(call->description,call->offset,call->whence,call->result,call->offset_borrow);
}
enum kernel_files_status kernel_files_lseek(
    struct kernel_files *files, int64_t fd, int64_t offset,
    uint64_t whence, int64_t *linux_result)
{
    struct kernel_open_file_description *description = 0;
    if (__builtin_expect((((uint64_t)(!kernel_files_is_live(files)) |
                           (uint64_t)(!linux_result)) != 0U), 0))
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
#if BOAROS_MAX_CPUS == 1
    if (__builtin_expect((((uint64_t)(whence != KERNEL_FILES_SEEK_SET) |
                           (uint64_t)(offset < 0)) == 0U), 1)) {
        KERNEL_IRQ_SCOPE(irq);
        struct kernel_files_record *record = files->record;
        if (__builtin_expect((uint64_t)fd < record->statistics.capacity, 1)) {
            struct kernel_open_file_description *file = record->slots[fd].description;
            if (__builtin_expect(file != NULL, 1)) {
                uint64_t bad = (uint64_t)(file->kind != KERNEL_OPEN_FILE_KIND_REGULAR) |
                               (uint64_t)(file->block != NULL) |
                               (uint64_t)(file->device != NULL) |
                               (uint64_t)(kernel_rwlock_busy_locked(&file->offset_lock.lock, 1) != 0)
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                             | file->readahead_cookie
#endif
                             ;
                if (__builtin_expect(bad == 0U, 1)) {
#if BOAROS_PAGE_CACHE_READAHEAD_PAGES
                    __atomic_store_n(&file->read_sequential, 0, __ATOMIC_RELAXED);
                    __atomic_store_n(&file->read_end, 0, __ATOMIC_RELAXED);
                    __atomic_store_n(&file->readahead_end,0,__ATOMIC_RELAXED);
                    __atomic_store_n(&file->readahead_pages,0,__ATOMIC_RELAXED);
#endif
                    file->offset = (uint64_t)offset;
                    *linux_result = offset;
                    return KERNEL_FILES_STATUS_OK;
                }
            }
        }
    }
    if (whence <= KERNEL_FILES_SEEK_CUR &&
        kernel_files_try_seek_regular(files, fd, offset, whence==KERNEL_FILES_SEEK_CUR,
            linux_result))
        return KERNEL_FILES_STATUS_OK;
#endif
    bool borrowed;
    enum kernel_files_status status = scalar_data_file(files, fd, &description, linux_result, &borrowed);
    if (status != KERNEL_FILES_STATUS_OK || *linux_result) return status;
#if BOAROS_MAX_CPUS > 1
    if (whence <= KERNEL_FILES_SEEK_CUR &&
        description->kind == KERNEL_OPEN_FILE_KIND_REGULAR &&
        !description->block && !description->device &&
        kernel_open_file_try_seek_regular(description, offset,
            whence == KERNEL_FILES_SEEK_CUR, linux_result))
        return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
#endif
    if(description->kind==KERNEL_OPEN_FILE_KIND_PIDFD) {
        *linux_result=-KERNEL_ESPIPE;
        return scalar_data_done(files,&description,KERNEL_FILES_STATUS_OK,borrowed);
    }
    if (whence > 4U) {
        *linux_result = -KERNEL_EINVAL;
        return scalar_data_done(files, &description, KERNEL_FILES_STATUS_OK, borrowed);
    }
    status = lseek_pinned(description, offset, whence, linux_result,NULL);
    return scalar_data_done(files, &description, status, borrowed);
}

static enum kernel_files_status truncate_pinned(struct kernel_open_file_description *description,
    uint64_t length,int64_t *linux_result,const struct kernel_lock_guard *borrowed,
    struct kernel_vfs_size_limit *limit)
{
    if (description->kind == KERNEL_OPEN_FILE_KIND_SECRETMEM) {
        if (length > limit->maximum) {
            limit->exceeded = 1;
            *linux_result = -KERNEL_EFBIG;
        } else {
            uint64_t empty = 0;
            *linux_result = __atomic_compare_exchange_n(&description->file.size, &empty,
                length, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED) ? 0 : -KERNEL_EINVAL;
        }
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_vfs_file_metadata_requires_cpu0(&description->file)) {
        if (!regular_caller_ready()) return KERNEL_FILES_STATUS_STATE;
        KERNEL_LOCK_SCOPE(operation);
        kernel_vfs_file_write_lock(&description->file, &operation);
        struct regular_call call={.description=description,.length=length,.result=linux_result,
            .operation_borrow=&operation,.size_limit=limit};
        return regular_dispatch(&call,truncate_cpu0);
    }

    if (kernel_open_file_kind(description) == KERNEL_OPEN_FILE_KIND_DIRECTORY) {
        *linux_result = -KERNEL_EISDIR;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_open_file_kind(description) != KERNEL_OPEN_FILE_KIND_REGULAR) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (!kernel_files_description_writable(description)) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    *linux_result=kernel_vfs_ftruncate_borrowing(&description->file,length,borrowed,limit);
    return KERNEL_FILES_STATUS_OK;
}
static void truncate_cpu0(void *argument)
{
    struct regular_call *call=argument;
    call->status=truncate_pinned(call->description,call->length,call->result,call->operation_borrow,call->size_limit);
}
enum kernel_files_status kernel_files_truncate_owned(
    struct kernel_open_file_description *description, uint64_t length,
    int64_t *linux_result)
{
    struct kernel_vfs_size_limit limit = {.maximum = kernel_task_current_fsize_limit()};
    enum kernel_files_status status = truncate_pinned(description, length, linux_result, NULL, &limit);
    kernel_files_size_limit_notify(&limit);
    return status;
}

enum kernel_files_status kernel_files_ftruncate(struct kernel_files *files,int64_t fd,
    uint64_t length,int64_t *linux_result)
{
    if (!kernel_files_is_live(files) || !linux_result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    struct kernel_open_file_description *description=0;
    enum kernel_files_status status=kernel_files_pin_data(files,fd,&description,linux_result);
    if (status || *linux_result) return status;
    status=kernel_files_truncate_owned(description,length,linux_result);
    return kernel_files_release_io(files,&description,status);
}

enum kernel_files_status kernel_files_getdents(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int64_t fd,
    uint64_t user_buffer,
    uint64_t count,
    int64_t *linux_result)
{
    struct kernel_open_file_description *description;
    unsigned char small[(19U + 256U + 7U) & ~(size_t)7U];
    struct kernel_task_io_buffer scratch = {0};
    uint64_t request, total = 0;
    enum kernel_files_status status = KERNEL_FILES_STATUS_OK;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_FILES_PIN_SCOPE(pin_guard);
    description = kernel_files_hold_fd(files, fd, &pin_guard);
    if (description == 0) {
        *linux_result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_open_file_kind(description) == KERNEL_OPEN_FILE_KIND_PATH) {
        *linux_result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_open_file_kind(description) !=
        KERNEL_OPEN_FILE_KIND_DIRECTORY) {
        *linux_result = -KERNEL_ENOTDIR;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_user_range_check(user_buffer, (size_t)count) !=
        KERNEL_UACCESS_STATUS_OK) {
        *linux_result = -KERNEL_EFAULT;
        return KERNEL_FILES_STATUS_OK;
    }
    request = count > KERNEL_FILES_MAX_RW_COUNT
                  ? KERNEL_FILES_MAX_RW_COUNT
                  : count;

    KERNEL_SERVICE_SCOPE_IF(service, kernel_vfs_namespace_requires_cpu0(description->file.mount));
    KERNEL_LOCK_SCOPE(offset_guard);
    kernel_mutex_lock(&description->offset_lock, &offset_guard);
    uint32_t open_flags = kernel_open_file_flags(description);
    const uint32_t *access_flags = &open_flags;
    /* Reuse the task's retained I/O page, not a page on the single-page
     * kernel stack. Allocation failure falls back to the same bounded path. */
    size_t capacity = sizeof(small);
    unsigned char *data = small;
    if (request > capacity &&
        kernel_task_io_buffer_acquire(&scratch, mm->allocator) == KERNEL_TASK_STATUS_OK) {
        data = scratch.data;
        capacity = BOAROS_PAGE_SIZE;
    }
    do {
        uint64_t remaining = request - total;
        uint64_t position = description->offset;
        struct kernel_vfs_dir_batch batch = {
            .data = data,
            .capacity = remaining < capacity ? (size_t)remaining : capacity,
            .position = position,
        };
        int fill_result = kernel_vfs_read_directory(&description->file, &batch, access_flags);
        access_flags = NULL;
        size_t copied = 0, complete = 0;
        enum kernel_uaccess_status access = KERNEL_UACCESS_STATUS_OK;
        /* Drop all namespace/backend locks before faulting user memory.
         * offset_lock still serializes dup/fork readers and directory seeks. */
        if (batch.used)
            access = kernel_copy_to_user(mm, user_buffer + total, data, batch.used, &copied);
        if ((access != KERNEL_UACCESS_STATUS_OK && access != KERNEL_UACCESS_STATUS_FAULT) ||
            copied > batch.used || (!access && copied != batch.used)) {
            status = KERNEL_FILES_STATUS_STATE;
            break;
        }
        if (access == KERNEL_UACCESS_STATUS_OK) {
            complete = batch.used;
            position = batch.position;
        } else {
            /* A fault can split any record. Only complete records count;
             * the failed record's cookie is retried even if bytes escaped. */
            while (complete < copied) {
                size_t length = (size_t)data[complete + 16] | ((size_t)data[complete + 17] << 8);
                if (length > copied - complete) break;
                position = 0;
                for (unsigned byte = 0; byte < 8; byte++)
                    position |= (uint64_t)data[complete + 8 + byte] << (8U * byte);
                complete += length;
            }
        }
        /* Directory cookies use the same offset lock as seek. Committing a
         * read here does not seek or reset regular-file read prediction. */
        description->offset = position;
        total += complete;
        if (access == KERNEL_UACCESS_STATUS_FAULT) {
            *linux_result = total ? (int64_t)total : -KERNEL_EFAULT;
            break;
        }
        if (fill_result <= 0) {
            *linux_result = total ? (int64_t)total : fill_result;
            if (!fill_result) kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
            break;
        }
        if (!batch.used) {
            *linux_result = total ? (int64_t)total : -KERNEL_EINVAL;
            break;
        }
        if (total == request) {
            *linux_result = (int64_t)total;
            kernel_vfs_notify_file(&description->file, VFS_NOTIFY_ACCESS);
            break;
        }
        /* A short user buffer ends the call. A full scratch batch instead
         * continues from the last accepted opaque cookie, never from zero. */
        if (remaining <= capacity || request - total < 24U) {
            *linux_result = (int64_t)total;
            break;
        }
    } while (total < request);
    if (scratch.allocator) kernel_task_io_buffer_release(&scratch);
    KERNEL_FILES_NOTE(files, bytes_read, total);
    return status;
}

#if BOAROS_COST_DIAGNOSTICS
int kernel_files_cost_descriptor(struct kernel_files *files, int64_t fd)
{
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *description = kernel_files_hold_fd(files, fd, &pin);
    return description && kernel_vfs_file_is_cost(&description->file);
}
#endif

/* Ring submissions retain the actual file description before dropping the
 * ring lock. Use the same operations and offset arbitration as synchronous
 * calls without looking up a potentially replaced descriptor number. */
int64_t kernel_files_uring_rw(struct kernel_files *files, struct kernel_mm *mm,
    struct kernel_open_file_description **owner, unsigned op, uint64_t buffer,
    uint64_t count, int64_t offset, uint32_t flags)
{
    buffer = kernel_user_access_address(buffer);
    struct kernel_open_file_description *file = *owner;
    int writing = op == 1 || op == 8, vector = op == 7 || op == 8;
    if (file->kind == KERNEL_OPEN_FILE_KIND_PATH ||
        (writing ? !kernel_files_description_writable(file) : !kernel_open_file_readable(file)))
        return -KERNEL_EBADF;
    if (offset < -1) return -KERNEL_EINVAL;
    if (offset >= 0 && op == 0 && !flags && file->kind == KERNEL_OPEN_FILE_KIND_REGULAR &&
        !(kernel_open_file_flags(file) & KERNEL_FILES_O_DIRECT)) {
        if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
        if (count > (uint64_t)(INT64_MAX - offset)) return -KERNEL_EINVAL;
        struct kernel_uaccess_iovec iov = {buffer, count};
        int64_t result = 0;
        if (pread_iov_pinned(files, mm, owner, &iov, 1, count, offset,
                POSITIONED_READ_SCALAR, &result)) return -KERNEL_EIO;
        if (result > 0 && *owner) kernel_vfs_notify_file(&file->file, VFS_NOTIFY_ACCESS);
        return result;
    }
    if (offset >= 0 && (file->kind == KERNEL_OPEN_FILE_KIND_REGULAR || file->block)) {
        struct kernel_aio_direct *direct = NULL;
        int64_t result = 0;
        int error = kernel_files_aio_rw(files, mm, owner, op, buffer, count,
            offset, flags, 0, &result, &direct);
        if (direct) {
            result = kernel_files_aio_direct_run(*owner, direct);
            kernel_files_aio_direct_free(direct);
        }
        return error ? error : result;
    }
    if (offset > 0) return -KERNEL_ESPIPE;
    if (vector && count > 1024) return -KERNEL_EINVAL;
    struct kernel_uaccess_iov_snapshot snapshot = {0};
    struct kernel_uaccess_iovec scalar = {buffer, count};
    const struct kernel_uaccess_iovec *iov = &scalar;
    size_t elements = 1;
    int64_t result = 0;
    enum kernel_files_status status = KERNEL_FILES_STATUS_OK;
    if (vector) {
        status = kernel_uaccess_iov_import(&snapshot, files->heap, mm, buffer, count, &result);
        if (status || result) goto out;
        iov = snapshot.view;
        elements = snapshot.count;
        count = snapshot.total;
    } else if (kernel_user_range_check(buffer, count) || scalar_empty_range_fault(buffer,count)) {
        result = -KERNEL_EFAULT;
        goto out;
    } else if (count > KERNEL_FILES_MAX_RW_COUNT) {
        count = KERNEL_FILES_MAX_RW_COUNT;
        scalar.length = count;
    }
    if (!count && vector) goto out;
    {
        KERNEL_LOCK_SCOPE(position);
        if (file->kind == KERNEL_OPEN_FILE_KIND_REGULAR ||
            file->kind == KERNEL_OPEN_FILE_KIND_GENERATED)
            kernel_mutex_lock(&file->offset_lock, &position);
        result = vector_request_error(file, kernel_open_file_offset(file), count, flags, false);
        if (result) goto out;
        if (writing) {
            if (file->device && file->device->writev) {
                status = file->device->writev(file->device_instance, kernel_task_current(),
                    files, owner, &snapshot.allocation, mm, iov, elements, count,
                    kernel_open_file_flags(file), &result);
            } else {
                status = write_request(files, mm, file, iov, elements, count, 0, 0,
                    &result, 0, position.lock ? &position : NULL, NULL, flags);
            }
            if (!status) account_write(files, result);
        } else {
            if (vector && count && file->file.notify_access_perm) {
                result = kernel_vfs_fanotify_permission(&file->file,VFS_NOTIFY_ACCESS_PERM,NULL);
                if (result) goto out;
            }
            status = read_pinned(files, mm, owner, iov, elements, count, !vector,
                &result, 0, NULL, NULL, NULL, position.lock ? &position : NULL);
            if (!status && result > 0 && *owner)
                kernel_vfs_notify_file(&(*owner)->file, VFS_NOTIFY_ACCESS);
        }
    }
out:
    kernel_uaccess_iov_cleanup(&snapshot, files->heap);
    return status ? -KERNEL_EIO : result;
}

int64_t kernel_files_uring_regular_rw(struct kernel_files *files,struct kernel_mm *mm,
    struct kernel_open_file_description **owner,const struct kernel_uaccess_iovec *iov,size_t elements,
    uint64_t count,int64_t offset,uint32_t flags,bool writing,enum kernel_uring_issue issue)
{
    bool try_inline=issue==KERNEL_URING_INLINE;
    struct kernel_open_file_description *file=*owner;
    if (writing ? !kernel_files_description_writable(file) : !kernel_open_file_readable(file))
        return -KERNEL_EBADF;
    if (offset<-1) return -KERNEL_EINVAL;
    /* A regular file worker carries the same credentials, size limit and
     * memory owner as the submitter. Keep shared offsets and partial writes
     * on the ordinary path. A miss by the worker must still resolve faults. */
    bool resident_only=issue==KERNEL_URING_WORKER_RESIDENT;
    if (writing && (try_inline || issue==KERNEL_URING_WORKER || resident_only)) {
        bool small=count<=KERNEL_PAGE_CACHE_WORKER_COPY && count<=BOAROS_PAGE_SIZE-((uint64_t)offset&BOAROS_PAGE_MASK);
        if (!flags && offset>=0 && elements==1 && count && (small || resident_only) &&
            count<=(uint64_t)INT64_MAX-offset && !file->device && !file->block) {
            uint32_t open_flags=kernel_open_file_flags(file);
#if BOAROS_MAX_CPUS == 1
            if (small_cached_write(file,count) && try_cached_pwrite(files,mm,file,
                    iov->base,count,open_flags,(uint64_t)offset))
                return (int64_t)count;
#else
            uint64_t pos=(uint64_t)offset;
            size_t written=try_cached_write_smp(files,mm,file,iov->base,count,open_flags,&pos,
                try_inline ? CACHE_WRITE_TRY : CACHE_WRITE_WORKER);
            if (written) return (int64_t)written;
#endif
        }
        if (try_inline || resident_only) return -KERNEL_EAGAIN;
    }
    bool nowait=!!(flags&KERNEL_RWF_NOWAIT);
    bool ready_read=!writing && !(kernel_open_file_flags(file)&KERNEL_FILES_O_DIRECT) &&
        kernel_vfs_node_cache_reporting(kernel_open_file_node(file));
    if (try_inline && (!ready_read || flags)) return -KERNEL_EAGAIN;
    if (resident_only && (!ready_read || file->file.notify_access_perm ||
        kernel_vfs_fanotify_access_nowait(&file->file))) return -KERNEL_EAGAIN;
#if BOAROS_MAX_CPUS > 1
    bool aligned_batch=false;
#if defined(__riscv)
    aligned_batch=try_inline && elements<=8 && offset>=0 && count>BOAROS_PAGE_SIZE &&
        count<=KERNEL_PAGE_CACHE_READ_BATCH_MAX*BOAROS_PAGE_SIZE &&
        !(((uint64_t)offset|count)&BOAROS_PAGE_MASK) &&
        !kernel_open_file_read_no_reuse(file);
    if (aligned_batch) {
        for (size_t i=0;i<elements;i++) {
            if (iov[i].length && ((iov[i].base|iov[i].length)&BOAROS_PAGE_MASK)) {
                aligned_batch=false;
                break;
            }
        }
    }
#endif
    if (try_inline && !aligned_batch && (elements!=1 || count>BOAROS_PAGE_SIZE))
        return -KERNEL_EAGAIN;
#else
    if (try_inline && (elements>8 || count>KERNEL_PAGE_CACHE_INLINE_READ_PAGES*BOAROS_PAGE_SIZE))
        return -KERNEL_EAGAIN;
#endif
    KERNEL_LOCK_SCOPE(guard);
    if (offset<0) {
        if (nowait || try_inline) {
            if (!kernel_mutex_try_lock(&file->offset_lock,&guard)) return -KERNEL_EAGAIN;
        } else kernel_mutex_lock(&file->offset_lock,&guard);
    }
    uint64_t position=offset<0?file->offset:(uint64_t)offset;
    int64_t result=vector_request_error(file,position,count,flags,ready_read);
    if (result || !count) return result;
#if BOAROS_MAX_CPUS > 1
    if (try_inline && !aligned_batch && count>BOAROS_PAGE_SIZE-(position&BOAROS_PAGE_MASK)) return -KERNEL_EAGAIN;
#endif
    enum kernel_files_status status=KERNEL_FILES_STATUS_OK;
    if (nowait || try_inline) {
        result=kernel_vfs_fanotify_access_nowait(&file->file);
        if (result) return result;
#if defined(__riscv) && BOAROS_MAX_CPUS > 1
        if (aligned_batch) {
            if (!kernel_page_cache_try_read_exact(&file->file,position,mm,iov,elements,count))
                return -KERNEL_EAGAIN;
            kernel_vfs_file_accessed_nowait(&file->file,kernel_open_file_flags(file));
            kernel_open_file_read_progress(file,position,count,0);
            KERNEL_FILES_NOTE(files,read_chunks,count>>BOAROS_PAGE_SHIFT);
            KERNEL_FILES_NOTE(files,bytes_read,count);
            result=(int64_t)count;
        } else
#endif
#if BOAROS_MAX_CPUS == 1
        if (try_inline && (elements!=1 || count>BOAROS_PAGE_SIZE-(position&BOAROS_PAGE_MASK) ||
            count>BOAROS_PAGE_SIZE-(iov->base&BOAROS_PAGE_MASK))) {
            kernel_preempt_disable();
            uint64_t size=kernel_open_file_size(file);
            size_t bytes=position<size?(count<size-position?count:size-position):0;
            int no_reuse=kernel_open_file_read_no_reuse(file);
            bool ready;
#if defined(__riscv) || defined(__loongarch__)
            if (bytes && bytes<=KERNEL_MM_COPY_READY_PAGES*BOAROS_PAGE_SIZE &&
                elements==1 && !no_reuse &&
                !((position|bytes
#if defined(__riscv)
                    |iov->base
#endif
                )&BOAROS_PAGE_MASK))
                ready=kernel_page_cache_try_read_pages_user(&file->file,position,mm,iov->base,bytes)==bytes;
            else
#endif
                ready=!bytes || kernel_page_cache_try_read_iov_user(&file->file,position,mm,
                    iov,(unsigned)elements,bytes,no_reuse);
            kernel_preempt_enable();
            if (!ready) return -KERNEL_EAGAIN;
            if (offset<0) file->offset=position+bytes;
            if (bytes) {
                kernel_vfs_file_accessed_nowait(&file->file,kernel_open_file_flags(file));
                kernel_open_file_read_progress(file,position,bytes,0);
                KERNEL_FILES_NOTE(files,read_chunks,((position&BOAROS_PAGE_MASK)+bytes+BOAROS_PAGE_MASK)>>BOAROS_PAGE_SHIFT);
                KERNEL_FILES_NOTE(files,bytes_read,bytes);
            }
            result=(int64_t)bytes;
        } else
#endif
        {
            /* The submitter already validated the vector and holds the offset
             * for a sequential read. A single-page hit can use the same
             * nonblocking copy as read(), without taking two page references. */
            size_t copied=0;
            if (try_inline && count<=BOAROS_PAGE_SIZE-(iov->base&BOAROS_PAGE_MASK) &&
                !kernel_open_file_read_no_reuse(file)) {
#if BOAROS_MAX_CPUS == 1
                KERNEL_IRQ_SCOPE(irq);
#endif
                copied=kernel_page_cache_try_read_user(&file->file,position,mm,
                    iov->base,count,NULL);
            }
            if (copied) {
                if (offset<0) file->offset=position+copied;
                KERNEL_FILES_NOTE(files,read_chunks,1);
                KERNEL_FILES_NOTE(files,bytes_read,copied);
                kernel_vfs_file_accessed_nowait(&file->file,kernel_open_file_flags(file));
                result=(int64_t)copied;
            } else {
                struct kernel_uaccess_iov_cursor cursor={iov,elements,0,0};
                result=read_ready_file(files,mm,file,&cursor,count,position,offset<0,nowait);
            }
        }
    } else if (writing) {
        status=write_request(files,mm,file,iov,elements,count,offset>=0,position,&result,
            0,guard.lock?&guard:NULL,NULL,flags);
        if (!status) account_write(files,result);
    } else {
        if (file->file.notify_access_perm) {
            if (guard.lock) kernel_lock_release(&guard);
            result=kernel_vfs_fanotify_permission(&file->file,VFS_NOTIFY_ACCESS_PERM,NULL);
            if (result) return result;
            if (offset<0) {
                kernel_mutex_lock(&file->offset_lock,&guard);
                result=vector_request_error(file,file->offset,count,flags,false);
                if (result) return result;
            }
        }
        size_t copied=0;
        if (ready_read && !flags && offset>=0 && elements==1 &&
            (count<=KERNEL_PAGE_CACHE_WORKER_COPY || resident_only) &&
            !kernel_open_file_read_no_reuse(file) && !file->device && !file->block &&
            !__atomic_load_n(&file->read_sequential,__ATOMIC_RELAXED) &&
            kernel_vfs_data_file(&file->file)==&file->file) {
            do {
                size_t step=count-copied;
                if (step>KERNEL_PAGE_CACHE_WORKER_COPY) step=KERNEL_PAGE_CACHE_WORKER_COPY;
                size_t moved=kernel_page_cache_try_read_worker(&file->file,position+copied,
                    mm,iov->base+copied,step);
                copied+=moved;
                if (moved!=step) break;
            } while (copied<count);
        }
        if (copied) {
            KERNEL_FILES_NOTE(files,read_chunks,1+(copied-1)/KERNEL_PAGE_CACHE_WORKER_COPY);
            KERNEL_FILES_NOTE(files,bytes_read,copied);
            kernel_vfs_file_accessed_nowait(&file->file,kernel_open_file_flags(file));
            result=(int64_t)copied;
        } else if (resident_only) {
            return -KERNEL_EAGAIN;
        } else if (offset<0 && issue==KERNEL_URING_RETRY && !file->device && !file->block &&
            !(kernel_open_file_flags(file)&KERNEL_FILES_O_DIRECT)) {
            /* The shared offset lock spans both the copied prefix and any
             * fault in the tail. A forced asynchronous read has no retry. */
            struct kernel_uaccess_iov_cursor cursor={iov,elements,0,0};
            status=read_file_data(files,mm,file,&cursor,count,0,&result,
                KERNEL_OPEN_FILE_KIND_REGULAR,&guard,READ_RETRY_TAIL);
        } else if (offset<0)
            status=read_pinned(files,mm,owner,iov,elements,count,0,&result,0,NULL,NULL,NULL,&guard);
        else
            status=pread_iov_pinned(files,mm,owner,iov,elements,count,offset,
                POSITIONED_READ_VECTOR,&result);
    }
    if (!writing && !status && result>0 && *owner)
        kernel_vfs_notify_file(&(*owner)->file,VFS_NOTIFY_ACCESS);
    return status ? -KERNEL_EIO : result;
}

int64_t kernel_files_uring_fixed_rw(struct kernel_files *files,
    struct kernel_open_file_description *file, int writing, const struct kernel_mm_long_pin *pins,
    size_t first, size_t count, int64_t offset, uint32_t flags)
{
    if (writing ? !kernel_files_description_writable(file) : !kernel_open_file_readable(file))
        return -KERNEL_EBADF;
    if (file->kind != KERNEL_OPEN_FILE_KIND_REGULAR || file->block || file->device)
        return -KERNEL_EOPNOTSUPP;
    if (offset < -1) return -KERNEL_EINVAL;
    KERNEL_SERVICE_SCOPE_IF(service, kernel_open_file_io_requires_cpu0(file));
    uint32_t status = kernel_open_file_flags(file);
    if (writing && kernel_vfs_file_mount_synchronous(&file->file)) status |= KERNEL_FILES_O_SYNC;
    if (flags & KERNEL_RWF_SYNC) status |= KERNEL_FILES_O_SYNC;
    else if (flags & KERNEL_RWF_DSYNC) status |= KERNEL_FILES_O_DSYNC;
    KERNEL_LOCK_SCOPE(guard);
    if (offset < 0 || (writing && (status & KERNEL_FILES_O_DSYNC)))
        kernel_mutex_lock(&file->offset_lock, &guard);
    uint64_t position = offset < 0 ? kernel_open_file_offset(file) : (uint64_t)offset;
    if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
    int error = vector_request_error(file, position, count, flags, false);
    if (error || !count) return error;
    if (writing) {
        int append = (flags & KERNEL_RWF_APPEND) ||
            ((status & KERNEL_FILES_O_APPEND) && !(flags & KERNEL_RWF_NOAPPEND));
        struct kernel_vfs_size_limit limit = {.maximum=kernel_task_current_fsize_limit()};
        struct kernel_vfs_user_write_result write = {0};
        error = kernel_vfs_write_long_pins(&file->file, pins, first, count, position, append,
            !!(status & KERNEL_FILES_O_DIRECT), &limit, &write);
        kernel_files_size_limit_notify(&limit);
        if (offset < 0 && write.written) file->offset = write.end_offset;
        account_write(files, write.written ? (int64_t)write.written : error);
        if (write.written && (status & KERNEL_FILES_O_DSYNC)) {
            error = kernel_vfs_sync_range_borrowing(&file->file, write.end_offset - write.written,
                write.end_offset, (status & KERNEL_FILES_O_SYNC) != KERNEL_FILES_O_SYNC,
                &file->observed_writeback_error, &guard);
            if (error) return error;
        }
        return write.written ? (int64_t)write.written : error;
    }
    if (file->file.notify_access_perm) {
        error = kernel_vfs_fanotify_permission(&file->file, VFS_NOTIFY_ACCESS_PERM, NULL);
        if (error) return error;
    }
    if (status & KERNEL_FILES_O_DIRECT) {
        size_t align = kernel_vfs_direct_alignment(&file->file);
        if (!align || first % align || count % align || position % align ||
            BOAROS_PAGE_SIZE % align) return -KERNEL_EINVAL;
    }
    kernel_vfs_file_accessed(&file->file, status);
    size_t total = 0;
    while (total < count) {
        size_t n = BOAROS_PAGE_SIZE - first;
        if (n > count - total) n = count - total;
        size_t done = 0;
        error = kernel_open_file_pread_mode(file, position + total, (unsigned char *)pins->page + first,
            n, status, &done);
        total += done;
        if (error || done != n) break;
        pins++;
        first = 0;
    }
    if (total) {
        if (offset < 0) file->offset = position + total;
        kernel_vfs_notify_file(&file->file, VFS_NOTIFY_ACCESS);
    }
    return total ? (int64_t)total : error;
}
