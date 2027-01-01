#include <kernel/bitops.h>
#include <arch/context.h>
#include <kernel/scheduler.h>
#include <kernel/async_io.h>
#include "private.h"
#include "../open_file_internal.h"
#include "../event_fd_internal.h"
#include "../lease.h"
#include "../pipe_internal.h"
#include "../record_lock.h"
#include <kernel/mqueue.h>
#include <kernel/tmpfs.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/namespace.h>
#include <kernel/credentials.h>
#include "../vfs_internal.h"
#include "../char_device_internal.h"
#include "../block_file_internal.h"

#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/mm.h>
#include <kernel/open_file.h>
#include <kernel/socket.h>
#include <kernel/uaccess.h>
#include <kernel/task.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define LINUX_O_APPEND UINT64_C(00002000)
#define LINUX_O_ACCMODE UINT64_C(00000003)
#define LINUX_O_NONBLOCK UINT64_C(00004000)
#define LINUX_O_CLOEXEC UINT64_C(02000000)

static int namespace_ioctl(struct kernel_files *files,struct kernel_namespace *ns,
    struct kernel_mm *mm,uint32_t command,uint64_t argument)
{
    switch (command) {
    case 0xb701U: /* NS_GET_USERNS */
    case 0xb702U: { /* NS_GET_PARENT */
        struct kernel_namespace *parent = NULL;
        int error=0;
        if (command==0xb701U || ns->type==KERNEL_NS_USER) {
            struct kernel_namespace *user=ns->user_owner;
            if (!user && ns->type!=KERNEL_NS_USER) user=kernel_userns_initial();
            if (!user || !kernel_userns_can_see(kernel_credentials_current()->user_namespace,user))
                return -KERNEL_EPERM;
            parent=kernel_namespace_get(user);
        } else error=kernel_pidns_parent(ns,&parent);
        if (error) return error;
        uint32_t fd;
        if (kernel_files_find_free_fd(files, &fd, &error)) __builtin_trap();
        if (!error) {
            struct kernel_files_fd_reservation reservation
                __attribute__((cleanup(kernel_files_cancel_reservation))) = {files, fd};
            struct kernel_open_file_description *owner = NULL;
            error = kernel_namespace_open(parent, files->heap, 0, &owner);
            if (!error) {
                if (kernel_files_install_new_owned_at(files, fd, KERNEL_FILES_FD_CLOEXEC, &owner))
                    __builtin_trap();
                reservation.files = NULL;
                error = (int)fd;
            }
        }
        kernel_namespace_put(parent);
        return error;
    }
    case 0xb703U: return ns->type; /* NS_GET_NSTYPE */
    case 0xb704U: { /* NS_GET_OWNER_UID */
        if(ns->type!=KERNEL_NS_USER)return -KERNEL_EINVAL;
        uint32_t uid=kernel_credentials_visible_id(kernel_credentials_current(),kernel_userns_owner_uid(ns),0);
        size_t copied=0;
        return kernel_copy_to_user(mm,argument,&uid,sizeof(uid),&copied) || copied!=sizeof(uid)?-KERNEL_EFAULT:0;
    }
    case 0x8004b706U: return kernel_pidns_translate(ns, (int32_t)argument, 1, 0);
    case 0x8004b707U: return kernel_pidns_translate(ns, (int32_t)argument, 1, 1);
    case 0x8004b708U: return kernel_pidns_translate(ns, (int32_t)argument, 0, 0);
    case 0x8004b709U: return kernel_pidns_translate(ns, (int32_t)argument, 0, 1);
    default: return -KERNEL_ENOTTY;
    }
}

enum kernel_files_status kernel_files_ioctl(
    struct kernel_files *files, struct kernel_mm *mm, int64_t fd,
    uint64_t command, uint64_t argument, int64_t *linux_result)
{
    struct kernel_open_file_description *description = 0;
    if (!kernel_files_is_live(files) || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_pin_data(files, fd, &description,
                                                       linux_result);
    if (status != KERNEL_FILES_STATUS_OK || *linux_result) return status;
    bool readable = command == KERNEL_FILES_FIONREAD &&
        (description->kind == KERNEL_OPEN_FILE_KIND_SOCKET ||
         description->kind == KERNEL_OPEN_FILE_KIND_PIPE ||
         (description->kind == KERNEL_OPEN_FILE_KIND_REGULAR &&
          !description->device && !description->block));
    /* A terminal query on a pipe or regular file has no device callback.
     * Dispatch the unsupported request locally after validating the fd. */
    KERNEL_SERVICE_SCOPE_IF(service, command != KERNEL_FILES_FIONBIO &&
        command != KERNEL_FILES_FIOASYNC && !readable &&
        description->kind!=KERNEL_OPEN_FILE_KIND_SECCOMP &&
        (description->block || (description->device && description->device->ioctl &&
         !(description->device->caller_termios && (command==0x5401 || command==0x802c542a))) ||
         description->kind==KERNEL_OPEN_FILE_KIND_NAMESPACE || ((command>>8)&0xffU)==0xb7U ||
         description->kind==KERNEL_OPEN_FILE_KIND_SOCKET ||
         command==1 || command==UINT32_C(0x80086601) || command==UINT32_C(0x40086602)));
    if (command == KERNEL_FILES_FIONBIO || command == KERNEL_FILES_FIOASYNC) {
        int32_t on=0;size_t copied=0;
        if (kernel_copy_from_user(mm,&on,argument,sizeof(on),&copied) || copied!=sizeof(on))
            *linux_result=-KERNEL_EFAULT;
        else if (command == KERNEL_FILES_FIOASYNC)
            *linux_result=kernel_open_file_fioasync(description,(int)fd,on);
        else {
            /* Change only this bit, without overwriting concurrent F_SETFL
             * updates to append, noatime or asynchronous notification. */
            if (on) __atomic_fetch_or(&description->open_flags,LINUX_O_NONBLOCK,__ATOMIC_RELAXED);
            else __atomic_fetch_and(&description->open_flags,~(uint32_t)LINUX_O_NONBLOCK,__ATOMIC_RELAXED);
            *linux_result=0;
        }
    } else if (command==1 && description->kind==KERNEL_OPEN_FILE_KIND_REGULAR &&
               !description->device && !description->block) {
        /* FIBMAP: the signed logical index and the physical result share a word. */
        int32_t block;
        size_t copied=0;
        if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_RAWIO))
            *linux_result=-KERNEL_EPERM;
        else if(kernel_copy_from_user(mm,&block,argument,sizeof(block),&copied) || copied!=sizeof(block))
            *linux_result=-KERNEL_EFAULT;
        else if(block<0)*linux_result=-KERNEL_EINVAL;
        else {
            *linux_result=kernel_vfs_bmap(&description->file,&block);
            if(kernel_copy_to_user(mm,argument,&block,sizeof(block),&copied) || copied!=sizeof(block))
                *linux_result=-KERNEL_EFAULT;
        }
    } else if (command==UINT32_C(0x80086601) || command==UINT32_C(0x40086602)) {
        uint32_t flags=0;
        size_t copied=0;
        int set=command==UINT32_C(0x40086602);
        if (set && (kernel_copy_from_user(mm,&flags,argument,sizeof(flags),&copied) || copied!=sizeof(flags)))
            *linux_result=-KERNEL_EFAULT;
        else {
            *linux_result=kernel_vfs_file_attributes(&description->file,set,&flags);
            if (!set && !*linux_result && (kernel_copy_to_user(mm,argument,&flags,sizeof(flags),&copied) || copied!=sizeof(flags)))
                *linux_result=-KERNEL_EFAULT;
        }
    } else if (readable) {
        int32_t bytes;
        if (description->kind == KERNEL_OPEN_FILE_KIND_PIPE) {
            KERNEL_RAW_SCOPE(guard,kernel_pipe_metadata_lock(description->pipe));
            bytes=(int32_t)description->pipe->bytes;
        } else if (description->kind == KERNEL_OPEN_FILE_KIND_REGULAR) {
            KERNEL_LOCK_SCOPE(offset);
            kernel_mutex_lock(&description->offset_lock,&offset);
            /* Linux copies the signed difference, even beyond EOF. */
            bytes=(int32_t)(kernel_open_file_size(description)-kernel_open_file_offset(description));
        } else {
            bytes=kernel_socket_readable_bytes(kernel_open_file_socket(description));
            if (bytes<0) *linux_result=bytes;
        }
        if (!*linux_result) {
            size_t copied=0;
            *linux_result=kernel_copy_to_user(mm,argument,&bytes,sizeof(bytes),&copied) ||
                copied!=sizeof(bytes) ? -KERNEL_EFAULT : 0;
        }
    } else if (description->kind==KERNEL_OPEN_FILE_KIND_SOCKET && command>=0x8901 && command<=0x8904) {
        int32_t value=0;size_t copied=0;
        if (command<=0x8902) {
            if (kernel_copy_from_user(mm,&value,argument,sizeof(value),&copied) || copied!=sizeof(value))
                *linux_result=-KERNEL_EFAULT;
            else *linux_result=kernel_open_file_async_fcntl(description,KERNEL_FILES_F_SETOWN,(uint32_t)value,mm);
        } else {
            value=(int32_t)kernel_open_file_async_fcntl(description,KERNEL_FILES_F_GETOWN,0,mm);
            *linux_result=kernel_copy_to_user(mm,argument,&value,sizeof(value),&copied) || copied!=sizeof(value)?-KERNEL_EFAULT:0;
        }
    } else {
        struct kernel_namespace *ns=(description->kind==KERNEL_OPEN_FILE_KIND_NAMESPACE ||
            ((command>>8)&0xffU)==0xb7U) ? kernel_namespace_file(description) : NULL;
        if(ns)*linux_result=(kernel_open_file_flags(description)&010000000U) ? -KERNEL_EBADF :
            namespace_ioctl(files,ns,mm,command,argument);
        else *linux_result = description->block ? kernel_block_file_ioctl(files, &description, mm, command, argument) :
        description->device && description->device->ioctl
        ? description->device->ioctl(description->device_instance, kernel_task_current(), files, &description, mm, command, argument) : -KERNEL_ENOTTY;
    }
    enum kernel_open_file_status release = kernel_open_file_release(&description);
    if (release == KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED && description) {
        kernel_files_queue_description(files, description);
        return KERNEL_FILES_STATUS_OK;
    }
    return release == KERNEL_OPEN_FILE_STATUS_OK ? KERNEL_FILES_STATUS_OK
                                                : KERNEL_FILES_STATUS_STATE;
}

static int empty_files(const struct kernel_files *files)
{
    return files->state == KERNEL_FILES_EMPTY && files->heap == 0 &&
           files->record == 0;
}

#if BOAROS_MAX_CPUS == 1
uint32_t kernel_files_cleanup_pending;
#endif

#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
int kernel_files_is_live(const struct kernel_files *files)
{
    if (!files || files->state != KERNEL_FILES_LIVE || !files->heap || !files->record)
        return 0;
    return 1;
}
#endif
int kernel_files_is_shared(const struct kernel_files *files)
{
    if (!kernel_files_is_live(files)) __builtin_trap();
    KERNEL_FILES_SCOPE(guard, files);
    return __atomic_load_n(&files->record->references, __ATOMIC_RELAXED) > 1;
}
static struct kernel_open_file_description *lookup_locked(
    const struct kernel_files *files, int64_t fd)
{
    return fd >= 0 && (uint64_t)fd < files->record->statistics.capacity
        ? files->record->slots[fd].description : 0;
}
#if BOAROS_MAX_CPUS == 1
bool kernel_files_try_seek_regular(struct kernel_files *files, int64_t fd,
    int64_t offset, bool relative, int64_t *result)
{
    /* On UP, local IRQ exclusion protects both the task-level FD table lookup
     * and the idle OFD offset update without acquiring the table raw lock. */
    KERNEL_IRQ_SCOPE(irq);
    struct kernel_open_file_description *file = lookup_locked(files, fd);
    return file && file->kind==KERNEL_OPEN_FILE_KIND_REGULAR && !file->block && !file->device &&
        kernel_open_file_try_seek_regular_irqs_off(file, offset, relative, result);
}
#endif
int kernel_files_next_open_fd(const struct kernel_files *files, int after, int *fd)
{
    if (!kernel_files_is_live(files) || !fd || after < -1) return -KERNEL_EINVAL;
    KERNEL_FILES_SCOPE(guard, files);
    for (uint32_t i = (uint32_t)(after + 1); i < files->record->statistics.capacity; i++)
        if (files->record->slots[i].description) { *fd = (int)i; return 0; }
    return -KERNEL_ENOENT;
}

static void finish_files(struct kernel_files *files,
                         enum kernel_files_state state)
{
    files->heap = 0;
    files->record = 0;
    files->nofile_limit = 0U;
    files->state = state;
}

static enum kernel_heap_status allocate_fd_bitmap(struct kernel_heap *heap,
    struct kernel_fd_bits **bitmap)
{
    return kernel_heap_allocate_zeroed(heap,
        KERNEL_FILES_BITMAP_WORDS(KERNEL_FILES_MAX_CAPACITY), sizeof(**bitmap),
        (void **)bitmap);
}

static uint32_t find_empty_locked(const struct kernel_files_record *record,
    uint32_t minimum, uint32_t upper)
{
    if (minimum >= upper) return upper;
    uint32_t word = minimum / 64U;
    uint64_t empty = ~record->bits[word].occupied >> (minimum % 64U);
    while (!empty) {
        minimum = ++word * 64U;
        if (minimum >= upper) return upper;
        empty = ~record->bits[word].occupied;
    }
    uint32_t fd = minimum + ((empty & 1U) ? 0U : kernel_first_set_u64(empty));
    return fd < upper ? fd : upper;
}

/* The caller clips upper to the capacity protected by metadata_lock. */
static uint32_t find_occupied_locked(const struct kernel_files_record *record,
    uint32_t minimum, uint32_t upper)
{
    if (minimum >= upper) return upper;
    uint32_t word = minimum / 64U;
    uint64_t occupied = record->bits[word].occupied >> (minimum % 64U);
    while (!occupied) {
        minimum = ++word * 64U;
        if (minimum >= upper) return upper;
        occupied = record->bits[word].occupied;
    }
    uint32_t fd = minimum + ((occupied & 1U) ? 0U : kernel_first_set_u64(occupied));
    return fd < upper ? fd : upper;
}

static void occupy_fd_locked(struct kernel_files_record *record, uint32_t fd)
{
    record->bits[fd / 64U].occupied |= UINT64_C(1) << (fd % 64U);
    if (fd == record->next_fd)
        record->next_fd = find_empty_locked(record, fd + 1U, record->statistics.capacity);
}

static void free_fd_locked(struct kernel_files_record *record, uint32_t fd)
{
    uint64_t keep = ~(UINT64_C(1) << (fd % 64U));
    record->bits[fd / 64U].occupied &= keep;
    record->bits[fd / 64U].ready &= keep;
    if (fd < record->next_fd) record->next_fd = fd;
}

/* Only a fork copy can start below the normal initial capacity. Its slots
 * share the record's allocation until the first successful expansion. */
#define FORK_INLINE_SLOTS 16U
struct small_files_record {
    struct kernel_files_record record;
    struct kernel_file_slot slots[FORK_INLINE_SLOTS];
};
_Static_assert(sizeof(struct small_files_record) <= 512U &&
    FORK_INLINE_SLOTS < KERNEL_FILES_INITIAL_CAPACITY, "small file table size class");

static enum kernel_files_status create_files(
    struct kernel_files *files,
    struct kernel_heap *heap,
    uint32_t capacity)
{
    struct kernel_files_record *record;
    struct kernel_file_slot *slots;
    enum kernel_heap_status heap_status;

    size_t bytes = capacity == FORK_INLINE_SLOTS
        ? sizeof(struct small_files_record) : sizeof(*record);
    heap_status = kernel_heap_allocate_zeroed(heap, 1U, bytes, (void **)&record);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return heap_status == KERNEL_HEAP_STATUS_EMPTY
                   ? KERNEL_FILES_STATUS_NO_MEMORY
                   : KERNEL_FILES_STATUS_STATE;
    }
    __atomic_store_n(&record->references, 1U, __ATOMIC_RELAXED);
    kernel_raw_rwlock_init(&record->metadata_lock, KERNEL_RAW_RANK_OBJECT);
    if (capacity == FORK_INLINE_SLOTS) {
        slots = ((struct small_files_record *)record)->slots;
    } else {
        heap_status = kernel_heap_allocate_zeroed(heap, capacity, sizeof(*slots), (void **)&slots);
        if (heap_status != KERNEL_HEAP_STATUS_OK) {
            kernel_heap_release(heap, record);
            return heap_status == KERNEL_HEAP_STATUS_EMPTY
                       ? KERNEL_FILES_STATUS_NO_MEMORY
                       : KERNEL_FILES_STATUS_STATE;
        }
    }
    record->bits = record->inline_bits;
    if (capacity > KERNEL_FILES_INLINE_BITMAP_CAPACITY) {
        heap_status = allocate_fd_bitmap(heap, &record->bits);
        if (heap_status != KERNEL_HEAP_STATUS_OK) {
            kernel_heap_release(heap, slots);
            kernel_heap_release(heap, record);
            return heap_status == KERNEL_HEAP_STATUS_EMPTY
                ? KERNEL_FILES_STATUS_NO_MEMORY : KERNEL_FILES_STATUS_STATE;
        }
    }
    record->slots = slots;
    record->statistics.capacity = capacity;
    files->heap = heap;
    files->record = record;
    files->nofile_limit = KERNEL_FILES_MAX_CAPACITY;
    files->state = KERNEL_FILES_LIVE;
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_create(
    struct kernel_files *files,
    struct kernel_heap *heap)
{
    if (files == 0 || heap == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (!empty_files(files)) {
        return KERNEL_FILES_STATUS_STATE;
    }
    return create_files(files, heap, KERNEL_FILES_INITIAL_CAPACITY);
}

static int description_in_domain(const struct kernel_files *files,
    const struct kernel_open_file_description *file)
{
    if (!file) return 1;
    if (file->heap != files->heap || kernel_open_file_has_epoll_watches(file) || file->record_locks ||
        file->device_opened || file->generated_ready) return 0;
    if (file->kind == KERNEL_OPEN_FILE_KIND_REGULAR)
        return !kernel_open_file_check_io_domain(file, files->heap, files->heap->page_allocator);
    return file->kind == KERNEL_OPEN_FILE_KIND_PIPE && file->pipe &&
        file->pipe->heap == files->heap && !file->pipe->fifo_node &&
        file->pipe->allocator == files->heap->page_allocator && !file->file.private_data && !kernel_pipe_check_task_domain(file->pipe);
}

/* 只检查受控任务的实际消费者；普通表、独立OFD与别名使用同一套同步。 */
enum kernel_files_status kernel_files_check_task_domain(
    const struct kernel_files *files, const struct kernel_mm *mm)
{
    kernel_assert_service_context();
    if (!kernel_files_is_live(files) || kernel_mm_check_files_domain(mm, files->heap))
        return KERNEL_FILES_STATUS_STATE;
    uint32_t capacity;
    { KERNEL_FILES_SCOPE(guard, files); capacity = files->record->statistics.capacity; }
    struct kernel_open_file_description **owners;
    if (kernel_heap_allocate_zeroed(files->heap, capacity, sizeof(*owners), (void **)&owners))
        return KERNEL_FILES_STATUS_NO_MEMORY;
    enum kernel_files_status status = KERNEL_FILES_STATUS_OK;
    {
        KERNEL_FILES_SCOPE(guard, files);
        if (capacity != files->record->statistics.capacity || files->record->record_locks ||
            files->record->retired) status = KERNEL_FILES_STATUS_STATE;
        else for (uint32_t i = 0; i < capacity; i++) {
            struct kernel_open_file_description *file = files->record->slots[i].description;
            if (files->record->slots[i].flags & KERNEL_FILES_FD_RESERVED) {
                status = KERNEL_FILES_STATUS_STATE;
                break;
            }
            if (file && kernel_open_file_acquire(file)) __builtin_trap();
            owners[i] = file;
        }
    }
    for (uint32_t i = 0; i < capacity; i++) {
        if (!description_in_domain(files, owners[i])) status = KERNEL_FILES_STATUS_STATE;
        if (owners[i] && kernel_open_file_release(&owners[i])) __builtin_trap();
    }
    kernel_heap_release(files->heap, owners);
    return status;
}

enum kernel_files_status kernel_files_acquire(
    struct kernel_files *destination,
    const struct kernel_files *source)
{
    if (destination == 0 || source == 0 || destination == source) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (!empty_files(destination) || !kernel_files_is_live(source) ||
        source->record == 0) {
        return KERNEL_FILES_STATUS_STATE;
    }
    KERNEL_FILES_SCOPE(guard, source);
    uint32_t references = __atomic_load_n(&source->record->references, __ATOMIC_RELAXED);
    if (!references || references == UINT32_MAX)
        return KERNEL_FILES_STATUS_STATE;
    __atomic_store_n(&source->record->references, references + 1U, __ATOMIC_RELAXED);
    destination->heap = source->heap;
    destination->record = source->record;
    destination->nofile_limit = source->nofile_limit;
    destination->state = KERNEL_FILES_LIVE;
    return KERNEL_FILES_STATUS_OK;
}

static inline bool files_sole_owner(const struct kernel_files *files)
{
    struct kernel_task *task = arch_current_thread_get();
    return task && files == &task->files && task->arch.user_mode == 1U &&
        __atomic_load_n(&files->record->references, __ATOMIC_ACQUIRE) == 1U;
}

static enum kernel_files_status fork_files_range(
    struct kernel_files *destination, const struct kernel_files *source,
    int exclude, uint32_t first, uint32_t last)
{
    enum kernel_files_status status;

    if (destination == 0 || source == 0 || destination == source) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (!empty_files(destination) || !kernel_files_is_live(source)) {
        return KERNEL_FILES_STATUS_STATE;
    }
Retry:
    ;
    uint32_t capacity;
    struct kernel_files_record *src = source->record;
    /* Only the executing user owner can add another sharer or change its
     * sole table. A shared source must be rechecked after allocation. */
    bool sole = files_sole_owner(source);
    if (sole) {
        capacity = src->statistics.capacity;
        if (capacity <= 64U && !(src->bits[0].occupied >> FORK_INLINE_SLOTS))
            capacity = FORK_INLINE_SLOTS;
    } else {
        KERNEL_FILES_SCOPE(guard, source);
        capacity = src->statistics.capacity;
    }
    status = create_files(destination, source->heap, capacity);
    if (status != KERNEL_FILES_STATUS_OK) {
        return status;
    }
    destination->nofile_limit = source->nofile_limit;
    struct kernel_raw_guard source_guard = {.lock = NULL};
    if (!sole) {
        kernel_raw_rwlock_write_acquire(&src->metadata_lock, &source_guard);
        if (src->statistics.capacity != capacity) {
            kernel_raw_lock_release(&source_guard);
            if (kernel_files_release(destination)) __builtin_trap();
            *destination = (struct kernel_files){0};
            goto Retry;
        }
    }
    struct kernel_files_record *copy = destination->record;
    uint32_t next = 0;
    for (uint32_t cursor = 0; cursor < capacity;) {
        /* The prefix before next_fd has no holes, but may have reservations. */
        uint32_t fd = cursor < src->next_fd ? cursor : find_occupied_locked(src, cursor, capacity);
        if (fd == capacity) break;
        cursor = fd + 1U;
        if (exclude && fd >= first && fd <= last) {
            cursor = last >= capacity - 1U ? capacity : last + 1U;
            continue;
        }
        const struct kernel_file_slot *slot = &src->slots[fd];
        /* In-flight reservations belong exclusively to the source table. */
        if (!slot->description) continue;
        if (kernel_open_file_acquire(slot->description) != KERNEL_OPEN_FILE_STATUS_OK) {
            status = KERNEL_FILES_STATUS_STATE;
            break;
        }
        copy->slots[fd] = *slot;
        uint64_t bit = UINT64_C(1) << (fd % 64U);
        copy->bits[fd / 64U].occupied |= bit;
        copy->bits[fd / 64U].ready |= src->bits[fd / 64U].ready & bit;
        if (fd == next) next++;
        copy->statistics.current_open_fds++;
        if (slot->flags & KERNEL_FILES_FD_CLOEXEC)
            copy->statistics.close_on_exec_fds++;
    }
    kernel_raw_scope_release(&source_guard);
    if (status == KERNEL_FILES_STATUS_OK) {
        copy->next_fd = next;
        copy->statistics.peak_open_fds = copy->statistics.current_open_fds;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_files_release(destination) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_FILES_STATUS_CLEANUP_REQUIRED;
    }
    return status;
}

enum kernel_files_status kernel_files_fork(struct kernel_files *destination,
    const struct kernel_files *source)
{ return fork_files_range(destination, source, 0, 0, 0); }

enum kernel_files_status kernel_files_fork_except(struct kernel_files *destination,
    const struct kernel_files *source, uint32_t first, uint32_t last)
{ return fork_files_range(destination, source, 1, first, last); }

enum kernel_files_status kernel_files_move(
    struct kernel_files *destination,
    struct kernel_files *source)
{
    if (destination == 0 || source == 0 || destination == source) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (!empty_files(destination) ||
        (source->state != KERNEL_FILES_LIVE &&
         source->state != KERNEL_FILES_CLEANUP) ||
        source->heap == 0 || source->record == 0) {
        return KERNEL_FILES_STATUS_STATE;
    }
    *destination = *source;
    finish_files(source, KERNEL_FILES_MOVED);
    return KERNEL_FILES_STATUS_OK;
}

void kernel_files_release_allocation(
    struct kernel_files *files,
    void *pointer)
{
    kernel_heap_release(files->heap, pointer);
}

static enum kernel_files_status cleanup_description(
    struct kernel_files *files,
    struct kernel_open_file_description *description)
{
    enum kernel_open_file_status status =
        kernel_open_file_release(&description);

    (void)files;
    return status == KERNEL_OPEN_FILE_STATUS_OK
               ? KERNEL_FILES_STATUS_OK
               : status == KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED
                     ? KERNEL_FILES_STATUS_CLEANUP_REQUIRED
                     : KERNEL_FILES_STATUS_STATE;
}

enum kernel_files_status kernel_files_drain_file_cleanup(
    struct kernel_files *files)
{
    if (!__atomic_load_n(&files->record->cleanup.first,__ATOMIC_ACQUIRE)) return KERNEL_FILES_STATUS_OK;
    struct kernel_open_file_description *pending;
    { KERNEL_FILES_SCOPE(guard, files);
      pending=files->record->cleanup.first; files->record->cleanup.first=0; }
    struct kernel_open_file_description *failed = 0;
    while (pending) {
        struct kernel_open_file_description *description = pending;
        pending = description->cleanup_next;
        description->cleanup_next = 0;
#if BOAROS_MAX_CPUS == 1
        __atomic_fetch_sub(&kernel_files_cleanup_pending, 1U, __ATOMIC_ACQ_REL);
#endif
        enum kernel_files_status status = cleanup_description(files, description);
        if (status != KERNEL_FILES_STATUS_OK) {
            if (status != KERNEL_FILES_STATUS_CLEANUP_REQUIRED) __builtin_trap();
            description->cleanup_next = failed;
            failed = description;
        }
    }
    int error = failed != 0;
    while (failed) {
        struct kernel_open_file_description *description = failed;
        failed = description->cleanup_next;
        description->cleanup_next = 0;
        kernel_files_queue_description(files, description);
    }
    return error ? KERNEL_FILES_STATUS_CLEANUP_REQUIRED : KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status ensure_slot_capacity(
    struct kernel_files *files, uint32_t needed, int64_t *linux_result)
{
    *linux_result = 0;
    if (needed > KERNEL_FILES_MAX_CAPACITY) { *linux_result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK; }
    struct kernel_files_record *record=files->record;
    uint32_t observed;
    { KERNEL_FILES_SCOPE(guard, files); observed=record->statistics.capacity; }
    if (needed <= observed) return KERNEL_FILES_STATUS_OK;
    uint32_t capacity=observed;
    while (capacity < needed) capacity *= 2;
    struct kernel_file_slot *candidate=0, *old=0;
    struct kernel_fd_bits *bitmap=0;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(files->heap,
        capacity, sizeof(*candidate), (void **)&candidate);
    if (!status && capacity > KERNEL_FILES_INLINE_BITMAP_CAPACITY &&
        observed <= KERNEL_FILES_INLINE_BITMAP_CAPACITY) {
        status=allocate_fd_bitmap(files->heap, &bitmap);
        if (status) kernel_heap_release(files->heap, candidate);
    }
    if (status == KERNEL_HEAP_STATUS_EMPTY) { *linux_result=-KERNEL_ENOMEM; return KERNEL_FILES_STATUS_OK; }
    if (status != KERNEL_HEAP_STATUS_OK) return KERNEL_FILES_STATUS_STATE;
    {
        KERNEL_FILES_SCOPE(guard, files);
        uint32_t current=record->statistics.capacity;
        if (needed > current) {
            if (current >= capacity || current > KERNEL_FILES_MAX_CAPACITY/2) __builtin_trap();
            /* 最大旧数组512槽，即8KiB；发布后旧数组只有本调用者拥有。 */
            memcpy(candidate, record->slots, current * sizeof(*candidate));
            if (current != FORK_INLINE_SLOTS) old=record->slots;
            if (bitmap && current <= KERNEL_FILES_INLINE_BITMAP_CAPACITY) {
                memcpy(bitmap, record->inline_bits, sizeof(record->inline_bits));
                record->bits=bitmap;
                bitmap=0;
            }
            record->slots=candidate;
            record->statistics.capacity=capacity;
            candidate=0;
        }
    }
    if (old) kernel_heap_release(files->heap, old);
    if (candidate) kernel_heap_release(files->heap, candidate);
    if (bitmap) kernel_heap_release(files->heap, bitmap);
    return KERNEL_FILES_STATUS_OK;
}
/* Only detached, fully closed descriptions reach this list. Bound storage
 * per table independently of the descriptor limit and machine page size. */
enum { DESCRIPTION_CACHE_LIMIT = 8 };
static struct kernel_open_file_description *pop_description(struct kernel_files_record *record)
{
    struct kernel_open_file_description *cached = record->cached_description;
    if (cached) {
        record->cached_description = cached->cleanup_next;
        record->cached_count--;
        cached->cleanup_next = NULL;
    }
    return cached;
}

/* 找到编号时取得预留owner，直到安装或取消，close/dup不能接管它。 */
enum kernel_files_status kernel_files_reserve_open(
    struct kernel_files *files, uint32_t *fd, int *linux_result,
    struct kernel_open_file_storage *prealloc)
{
    *linux_result=0;
    struct kernel_files_record *record=files->record;
    for (;;) {
        uint32_t needed;
        {
            FILE_SLOT_SCOPE(guard, files);
            uint32_t index=record->next_fd;
            if (index < record->statistics.capacity && index < files->nofile_limit) {
                record->slots[index].flags=KERNEL_FILES_FD_RESERVED;
                occupy_fd_locked(record, index);
                if (prealloc) {
                    prealloc->storage=pop_description(record);
                    prealloc->recycled=prealloc->storage!=NULL;
                }
                *fd=index;
                return KERNEL_FILES_STATUS_OK;
            }
            if (index >= files->nofile_limit || index >= KERNEL_FILES_MAX_CAPACITY) {
                *linux_result=-KERNEL_EMFILE; return KERNEL_FILES_STATUS_OK;
            }
            needed=index+1;
        }
        int64_t result;
        enum kernel_files_status status=ensure_slot_capacity(files, needed, &result);
        if (status || result) {
            *linux_result=(int)result;
            return status;
        }
    }
}

enum kernel_files_status kernel_files_find_free_fd(
    struct kernel_files *files, uint32_t *fd, int *linux_result)
{
    if (!kernel_files_is_live(files) || !fd || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    return kernel_files_reserve_open(files,fd,linux_result,NULL);
}

static void publish_fd_locked(struct kernel_files_record *record,
    struct kernel_file_slot *slot,uint32_t flags,struct kernel_open_file_description **owner)
{
    /* close_range(CLOEXEC) may update a reservation before its owner
     * publishes the description. Keep that flag on the installed slot. */
    flags |= slot->flags & KERNEL_FILES_FD_CLOEXEC;
    slot->description = *owner;
    if ((*owner)->kind == KERNEL_OPEN_FILE_KIND_REGULAR && !(*owner)->device) {
        unsigned fd = (unsigned)(slot - record->slots);
        record->bits[fd / 64U].ready |= UINT64_C(1) << (fd % 64U);
    }
    slot->flags = flags;
    record->statistics.current_open_fds++;
    if (record->statistics.current_open_fds > record->statistics.peak_open_fds)
        record->statistics.peak_open_fds = record->statistics.current_open_fds;
    if (flags & KERNEL_FILES_FD_CLOEXEC) record->statistics.close_on_exec_fds++;
    *owner = NULL;
}

enum kernel_files_status kernel_files_install_owned_locked(
    struct kernel_files *files,
    uint32_t fd,
    uint32_t fd_flags,
    struct kernel_open_file_description **owner)
{
    struct kernel_file_slot *slot;

    if (owner == 0 || *owner == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (fd >= files->record->statistics.capacity ||
        (fd_flags & ~KERNEL_FILES_FD_CLOEXEC) != 0U) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    slot = &files->record->slots[fd];
    if (files->record->next_fd > files->record->statistics.capacity ||
        slot->description != 0 || (slot->flags != 0U &&
            (slot->flags & ~KERNEL_FILES_FD_CLOEXEC) != KERNEL_FILES_FD_RESERVED) ||
        files->record->statistics.current_open_fds >=
            files->record->statistics.capacity ||
        files->record->statistics.close_on_exec_fds >
            files->record->statistics.current_open_fds) {
        return KERNEL_FILES_STATUS_STATE;
    }

    if (!slot->flags) occupy_fd_locked(files->record, fd);
    publish_fd_locked(files->record, slot, fd_flags, owner);
    return KERNEL_FILES_STATUS_OK;
}

void kernel_files_install_reserved(struct kernel_files_fd_reservation *reservation,
    uint32_t flags, struct kernel_open_file_description **owner)
{
    struct kernel_files *files=reservation->files;
    FILE_SLOT_SCOPE(guard, files);
    struct kernel_files_record *record=files->record;
    struct kernel_file_slot *slot=&record->slots[reservation->fd];
    if ((slot->flags & ~KERNEL_FILES_FD_CLOEXEC)!=KERNEL_FILES_FD_RESERVED)
        __builtin_trap();
    publish_fd_locked(record, slot, flags, owner);
    reservation->files=NULL;
}

static bool install_unreserved_next(struct kernel_files *files,
    uint32_t flags, struct kernel_open_file_description **owner, uint32_t *fd_out)
{
    FILE_SLOT_SCOPE(guard, files);
    struct kernel_files_record *record = files->record;
    uint32_t fd = record->next_fd;
    if (fd >= record->statistics.capacity || fd >= files->nofile_limit)
        return false;
    struct kernel_file_slot *slot = &record->slots[fd];
    if (slot->description || slot->flags) return false;
    occupy_fd_locked(record, fd);
    publish_fd_locked(record, slot, flags, owner);
    *fd_out = fd;
    return true;
}

/* An already constructed object needs no separate reservation until the
 * table has to grow. On failure the caller retains the description. */
enum kernel_files_status kernel_files_install_ready(struct kernel_files *files,
    uint32_t flags, struct kernel_open_file_description **owner, int64_t *result)
{
    uint32_t fd;
    if (!install_unreserved_next(files, flags, owner, &fd)) {
        int error = 0;
        enum kernel_files_status status = kernel_files_find_free_fd(files, &fd, &error);
        if (status || error) {
            *result = error;
            return status;
        }
        struct kernel_files_fd_reservation reservation = {files, fd};
        kernel_files_install_reserved(&reservation, flags, owner);
    }
    *result = fd;
    return KERNEL_FILES_STATUS_OK;
}

struct kernel_open_file_description *kernel_files_take_cached_description(struct kernel_files *files)
{
    struct kernel_files_record *record = files->record;
    if (__builtin_expect(files_sole_owner(files), 1)) return pop_description(record);
    KERNEL_FILES_SCOPE(guard, files);
    return pop_description(record);
}

static bool cache_description(struct kernel_files_record *record,
    struct kernel_open_file_description *description)
{
    if (record->retired || record->cached_count == DESCRIPTION_CACHE_LIMIT) return false;
    description->cleanup_next = record->cached_description;
    record->cached_description = description;
    record->cached_count++;
    return true;
}

void kernel_files_return_cached_description(struct kernel_files *files,
    struct kernel_open_file_description *description)
{
    if (!description) return;
    struct kernel_files_record *record = files->record;
    if (description->heap == files->heap) {
        if (__builtin_expect(files_sole_owner(files), 1)) {
            if (cache_description(record, description)) return;
        } else {
            KERNEL_FILES_SCOPE(guard, files);
            if (cache_description(record, description)) return;
        }
    }
    kernel_heap_release(description->heap, description);
}

enum kernel_files_status kernel_files_install_new_owned_at(
    struct kernel_files *files,
    uint32_t fd,
    uint32_t fd_flags,
    struct kernel_open_file_description **owner)
{
    if (!kernel_files_is_live(files)) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_SCOPE(guard, files);
    return kernel_files_install_owned_locked(files, fd, fd_flags, owner);
}

enum kernel_files_status kernel_files_install_shared_acquired_at(
    struct kernel_files *files,
    uint32_t fd,
    uint32_t fd_flags,
    struct kernel_open_file_description **owner)
{
    if (!kernel_files_is_live(files)) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_SCOPE(guard, files);
    return kernel_files_install_owned_locked(files, fd, fd_flags, owner);
}

enum kernel_files_status kernel_files_install_pair_reserved(
    struct kernel_files_fd_reservation *first, struct kernel_files_fd_reservation *second,
    uint32_t flags, struct kernel_open_file_description **a,
    struct kernel_open_file_description **b)
{
    if (!first || !second || (flags & ~KERNEL_FILES_FD_CLOEXEC) ||
        !first->files || first->files!=second->files || first->fd==second->fd ||
        !a || !*a || !b || !*b) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    struct kernel_files *files=first->files;
    KERNEL_FILES_SCOPE(guard, files);
    if (first->fd>=files->record->statistics.capacity || second->fd>=files->record->statistics.capacity ||
        (files->record->slots[first->fd].flags & ~KERNEL_FILES_FD_CLOEXEC)!=KERNEL_FILES_FD_RESERVED ||
        (files->record->slots[second->fd].flags & ~KERNEL_FILES_FD_CLOEXEC)!=KERNEL_FILES_FD_RESERVED) __builtin_trap();
    if (kernel_files_install_owned_locked(files,first->fd,flags,a) ||
        kernel_files_install_owned_locked(files,second->fd,flags,b)) __builtin_trap();
    first->files=second->files=0;
    return KERNEL_FILES_STATUS_OK;
}

void kernel_files_queue_description(
    struct kernel_files *files,
    struct kernel_open_file_description *description)
{
    KERNEL_FILES_SCOPE(guard, files);
    description->cleanup_next = files->record->cleanup.first;
    files->record->cleanup.first = description;
#if BOAROS_MAX_CPUS == 1
    __atomic_fetch_add(&kernel_files_cleanup_pending, 1U, __ATOMIC_RELEASE);
#endif
}

void kernel_files_cancel_reserved_fd(struct kernel_files_fd_reservation *reservation)
{
    KERNEL_FILES_SCOPE(guard, reservation->files);
    struct kernel_files_record *record = reservation->files->record;
    if (record->slots[reservation->fd].description ||
        (record->slots[reservation->fd].flags & ~KERNEL_FILES_FD_CLOEXEC) !=
            KERNEL_FILES_FD_RESERVED) __builtin_trap();
    record->slots[reservation->fd].flags = 0;
    free_fd_locked(record, reservation->fd);
    reservation->files = 0;
}

void kernel_files_pin_guard_release(struct kernel_files_pin_guard *guard)
{
    if (!guard->description) return;
    enum kernel_open_file_status status = kernel_open_file_release(&guard->description);
    if (status == KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED && guard->description) {
        kernel_files_queue_description(guard->files, guard->description);
        guard->description = 0;
    } else if (status != KERNEL_OPEN_FILE_STATUS_OK) __builtin_trap();
}
struct kernel_open_file_description *kernel_files_hold_fd(
    struct kernel_files *files, int64_t fd, struct kernel_files_pin_guard *guard)
{
    if (guard->description) __builtin_trap();
    KERNEL_FILES_READ_SCOPE(guard_lock, files);
    struct kernel_open_file_description *description = lookup_locked(files, fd);
    if (description && kernel_open_file_acquire(description) != KERNEL_OPEN_FILE_STATUS_OK) __builtin_trap();
    *guard = (struct kernel_files_pin_guard){files, description};
    return description;
}
void kernel_files_path_guard_release(struct kernel_vfs_path **path)
{
    if (*path && kernel_vfs_path_release(path) != 0) __builtin_trap();
}

int kernel_files_fd_matches(struct kernel_files *files, int64_t fd,
    const struct kernel_open_file_description *description)
{
    if (!kernel_files_is_live(files)) return 0;
    KERNEL_FILES_SCOPE(guard, files);
    return lookup_locked(files, fd)==description;
}

void kernel_files_pin_poll(struct kernel_files *files, struct poll_active *active, uint32_t count)
{
    enum { FD_BATCH = 8 };
    if (!kernel_files_is_live(files)) return;
    for (uint32_t first = 0; first < count; first += FD_BATCH) {
        uint32_t end = first + FD_BATCH < count ? first + FD_BATCH : count;
        KERNEL_FILES_READ_SCOPE(guard, files);
        for (uint32_t i = first; i < end; ++i) {
            struct kernel_open_file_description *file = lookup_locked(files, active[i].pfd.fd);
            if (file && kernel_open_file_acquire(file) == KERNEL_OPEN_FILE_STATUS_OK)
                active[i].file = file;
        }
    }
}

/* The slot keeps its description live until the file table guard drops.
 * Only sample state that requires neither an object lock nor a callback. */
static inline int poll_slot_ready(const struct kernel_open_file_description *file)
{
    if (!file || file->kind==KERNEL_OPEN_FILE_KIND_PATH) return KERNEL_POLLNVAL;
    if (file->device) return -1;
    switch (file->kind) {
    case KERNEL_OPEN_FILE_KIND_EVENTFD:
        return kernel_event_counter_snapshot(file);
    case KERNEL_OPEN_FILE_KIND_REGULAR:
    case KERNEL_OPEN_FILE_KIND_DIRECTORY:
    case KERNEL_OPEN_FILE_KIND_GENERATED:
    case KERNEL_OPEN_FILE_KIND_BLOCK:
        return KERNEL_POLLIN|KERNEL_POLLOUT|KERNEL_POLLRDNORM|KERNEL_POLLWRNORM;
    default:
        return -1;
    }
}

/* A sole user can borrow a slot until syscall return. On UP the table
 * guard excludes endpoint updates too. Shared SMP tables must drop their
 * lock before taking the same-rank socket lock and therefore need pins. */
static inline bool poll_borrow_unix(const struct kernel_files *files)
{
    return BOAROS_MAX_CPUS == 1 || files_sole_owner(files);
}

/* At most one of the two locks can be held. The borrowed SMP path
 * takes the UNIX lock lazily, while UP only needs the table guard. */
struct poll_guard {
    struct kernel_raw_read_guard reader;
    bool endpoint;
};

static inline void poll_guard_enter(struct poll_guard *guard, struct kernel_files *files, bool borrow)
{
    guard->reader.raw.lock = NULL;
    guard->endpoint = BOAROS_MAX_CPUS > 1 && borrow;
    if (!guard->endpoint)
        kernel_raw_rwlock_read_acquire(&files->record->metadata_lock, &guard->reader);
}

static inline void poll_guard_leave(struct poll_guard *guard)
{
    struct kernel_raw_guard *raw = &guard->reader.raw;
    if (!raw->lock) return;
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag = raw->cost;
    uint64_t wait = tag.epoch ? raw->wait_ticks : 0;
    uint64_t hold = tag.epoch ? kernel_cost_clock() - raw->hold_start : 0;
#endif
    if (guard->endpoint) kernel_raw_lock_release(raw);
    else kernel_raw_rwlock_read_release(&guard->reader);
#if BOAROS_COST_DIAGNOSTICS
    if (tag.epoch) {
        kernel_cost_add_tag(tag, guard->endpoint ? COST_NETWORK_STATE_WAIT_TICKS : COST_FD_TABLE_WAIT, wait);
        kernel_cost_add_tag(tag, guard->endpoint ? COST_NETWORK_STATE_HOLD_TICKS : COST_FD_TABLE_HOLD, hold);
    }
#endif
}

int kernel_files_poll_immediate(struct kernel_files *files, struct kernel_pollfd *fds,
    uint32_t count, uint32_t *completed)
{
    int ready = 0;
    bool borrow = poll_borrow_unix(files);
    for (uint32_t i = 0; i < count;) {
        uint32_t end = count - i > 64 ? i + 64 : count;
        struct poll_guard guard __attribute__((cleanup(poll_guard_leave)));
        poll_guard_enter(&guard, files, borrow);
        for (; i < end; i++) {
            struct kernel_pollfd *p = &fds[i];
            struct kernel_open_file_description *file = lookup_locked(files, p->fd);
            int mask;
            if (borrow && file && file->kind == KERNEL_OPEN_FILE_KIND_SOCKET && file->unix_socket) {
                if (end - i > KERNEL_SOCKET_POLL_BATCH) end = i + KERNEL_SOCKET_POLL_BATCH;
                mask = kernel_socket_unix_poll_snapshot(file->socket,
                    (uint16_t)p->events | KERNEL_POLLERR | KERNEL_POLLHUP, &guard.reader.raw);
            } else {
                mask = p->fd < 0 ? 0 : poll_slot_ready(file);
                if (mask < 0) {
                    *completed = i;
                    return ready;
                }
            }
            p->revents = mask & (p->events | KERNEL_POLLERR | KERNEL_POLLHUP | KERNEL_POLLNVAL);
            ready += p->revents != 0;
        }
    }
    *completed = count;
    return ready;
}

/* Called outside the table guard. The estimate excludes known fixed bits.
 * A concurrent replacement may require growing again. Under memory pressure
 * use a smaller batch if some of the remaining bits resolve directly. */
static int select_grow(struct kernel_files *files, struct select_snapshot *snapshot,
    unsigned capacity)
{
    unsigned count = snapshot->count;
    void *storage;
    size_t stride = sizeof(*snapshot->active);
    if (kernel_heap_allocate(files->heap, capacity * stride, &storage) != KERNEL_HEAP_STATUS_OK) {
        if (capacity <= count * 2U) return -KERNEL_ENOMEM;
        capacity = count * 2U;
        if (kernel_heap_allocate(files->heap, capacity * stride, &storage) != KERNEL_HEAP_STATUS_OK)
            return -KERNEL_ENOMEM;
    }
    memcpy(storage, snapshot->active, count * stride);
    if (count > KERNEL_SELECT_INLINE)
        kernel_heap_release(files->heap, snapshot->active);
    snapshot->active = storage;
    return (int)capacity;
}

/* Count a whole readiness word using integer operations, including on
 * targets where a compiler popcount would require vector registers. */
static inline unsigned select_count(uint64_t bits)
{
    bits -= (bits >> 1) & UINT64_C(0x5555555555555555);
    bits = (bits & UINT64_C(0x3333333333333333)) +
           ((bits >> 2) & UINT64_C(0x3333333333333333));
    bits = (bits + (bits >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (unsigned)((bits * UINT64_C(0x0101010101010101)) >> 56);
}

/* Keep the shared-table loop free of the borrowed endpoint guard: the
 * table and UNIX locks have equal rank and must never nest here. */
static inline __attribute__((always_inline)) int scan_select(
    struct kernel_files *files, unsigned nfds, const uint64_t *readfds,
    const uint64_t *writefds, const uint64_t *exceptfds, uint64_t *out_read,
    uint64_t *out_write, bool immediate, struct select_snapshot *snapshot, bool borrow)
{
    enum { SELECT_BATCH = 64, PIN_BATCH = 8 };
    unsigned capacity = KERNEL_SELECT_INLINE;
    int ready = 0;
    const unsigned words = KERNEL_FILES_BITMAP_WORDS(nfds);
    unsigned word = 0;
    uint64_t pending_bits = 0;
    while (word < words) {
        struct kernel_open_file_description *overflow = NULL;
        struct kernel_pollfd pending;
        unsigned left = SELECT_BATCH, pins = PIN_BATCH, estimate = 0;
        {
            struct poll_guard guard __attribute__((cleanup(poll_guard_leave)));
            poll_guard_enter(&guard, files, borrow);
            do {
                uint64_t reads = readfds[word], writes = writefds[word];
                uint64_t exceptions = exceptfds[word], rd = 0, wr = 0;
                if (!pending_bits) {
                    pending_bits = reads | writes | exceptions;
                    if (pending_bits) {
                        struct kernel_files_record *record = files->record;
                        if (word * 64U >= record->statistics.capacity) return -KERNEL_EBADF;
                        uint64_t fixed = record->bits[word].ready;
                        if (fixed) {
                            rd = reads & fixed;
                            wr = writes & fixed;
                            ready += select_count(rd) + select_count(wr);
                            pending_bits &= ~fixed;
                        }
                    }
                }
                unsigned next = 0;
                while (pending_bits && left && pins) {
                    unsigned pos = next;
                    if (!(pending_bits & (UINT64_C(1) << pos)))
                        pos = kernel_first_set_u64(pending_bits);
                    uint64_t bit = UINT64_C(1) << pos;
                    pending_bits ^= bit;
                    next = pos + 1;
                    left--;
                    unsigned fd = word * 64U + pos;
                    struct kernel_open_file_description *file = lookup_locked(files, fd);
                    if (!file) return -KERNEL_EBADF;
                    bool read = reads & bit, write = writes & bit;
                    /* The table pins the read endpoint. A nonempty pipe can
                     * satisfy select immediately. Empty anonymous pipes with
                     * a writer cannot report hangup; if we may sleep, retain
                     * the normal registration and recheck. Leave FIFO writer
                     * generations and final writer close to kernel_pipe_poll. */
                    if (file->kind == KERNEL_OPEN_FILE_KIND_PIPE && read &&
                        file->pipe_endpoint == KERNEL_PIPE_ENDPOINT_READ &&
                        file->pipe && !file->pipe->fifo_node) {
                        if (__atomic_load_n(&file->pipe->bytes, __ATOMIC_RELAXED)) {
                            rd |= bit;
                            ready++;
                            continue;
                        }
                        if ((immediate || ready) &&
                            __atomic_load_n(&file->pipe->writers, __ATOMIC_RELAXED))
                            continue;
                    }
                    int events;
                    if (borrow && file->kind == KERNEL_OPEN_FILE_KIND_SOCKET && file->unix_socket) {
                        if (left >= KERNEL_SOCKET_POLL_BATCH) left = KERNEL_SOCKET_POLL_BATCH - 1;
                        events = kernel_socket_unix_poll_snapshot(file->socket,
                            KERNEL_POLLIN | KERNEL_POLLERR | KERNEL_POLLHUP |
                            (write ? KERNEL_POLLOUT : 0), &guard.reader.raw);
                    } else {
                        events = poll_slot_ready(file);
                    }
                    if (events >= 0 && !(events & KERNEL_POLLNVAL)) {
                        if (read && (events & (KERNEL_POLLIN | KERNEL_POLLERR | KERNEL_POLLHUP))) {
                            rd |= bit;
                            ready++;
                        }
                        if (write && (events & (KERNEL_POLLOUT | KERNEL_POLLERR))) {
                            wr |= bit;
                            ready++;
                        }
                        /* A changing source must still register and recheck
                         * if this call might have to sleep. */
                        if (ready || immediate || (file->kind != KERNEL_OPEN_FILE_KIND_EVENTFD &&
                                                   file->kind != KERNEL_OPEN_FILE_KIND_SOCKET))
                            continue;
                    }
                    if (BOAROS_MAX_CPUS > 1 && borrow) poll_guard_leave(&guard);
                    if (kernel_open_file_acquire(file) != KERNEL_OPEN_FILE_STATUS_OK)
                        __builtin_trap();
                    pins--;
                    pending = (struct kernel_pollfd){
                        .fd = fd,
                        .events = (read ? KERNEL_POLLIN | KERNEL_POLLRDNORM : 0) |
                                  (write ? KERNEL_POLLOUT | KERNEL_POLLWRNORM : 0) |
                                  (exceptions & bit ? KERNEL_POLLPRI : 0)
                    };
                    if (snapshot->count == capacity) {
                        overflow = file;
                        const struct kernel_files_record *record = files->record;
                        unsigned limit = KERNEL_FILES_BITMAP_WORDS(record->statistics.capacity);
                        estimate = capacity + 1U + select_count(pending_bits);
                        for (unsigned w = word + 1; w < words && w < limit; ++w)
                            estimate += select_count((readfds[w] | writefds[w] | exceptfds[w]) &
                                                     ~record->bits[w].ready);
                        break;
                    }
                    unsigned i = snapshot->count++;
                    snapshot->active[i] = (struct poll_active){pending, file};
                }
                out_read[word] |= rd;
                out_write[word] |= wr;
                if (!pending_bits) word++;
                if (BOAROS_MAX_CPUS > 1 && borrow && guard.reader.raw.lock) break;
            } while (word < words && left && pins && !overflow);
        }
        if (overflow) {
            /* Keep the validated file across allocation, even if a concurrent
             * close or dup2 reuses this fd before we resume the scan. */
            int grown = select_grow(files, snapshot, estimate);
            if (grown < 0) {
                struct kernel_files_pin_guard pin = {files, overflow};
                kernel_files_pin_guard_release(&pin);
                return grown;
            }
            capacity = (unsigned)grown;
            unsigned i = snapshot->count++;
            snapshot->active[i] = (struct poll_active){pending, overflow};
        }
    }
    return ready;
}

#if BOAROS_MAX_CPUS > 1
static __attribute__((noinline)) int scan_shared_select(struct kernel_files *files, unsigned nfds, const uint64_t *readfds,
    const uint64_t *writefds, const uint64_t *exceptfds, uint64_t *out_read,
    uint64_t *out_write, bool immediate, struct select_snapshot *snapshot)
{
    return scan_select(files, nfds, readfds, writefds, exceptfds,
                       out_read, out_write, immediate, snapshot, false);
}
#endif

int kernel_files_scan_select(struct kernel_files *files, unsigned nfds, const uint64_t *readfds,
    const uint64_t *writefds, const uint64_t *exceptfds, uint64_t *out_read,
    uint64_t *out_write, bool immediate, struct select_snapshot *snapshot)
{
#if BOAROS_MAX_CPUS > 1
    if (!poll_borrow_unix(files))
        return scan_shared_select(files, nfds, readfds, writefds, exceptfds,
                                  out_read, out_write, immediate, snapshot);
#endif
    return scan_select(files, nfds, readfds, writefds, exceptfds,
                       out_read, out_write, immediate, snapshot, true);
}

enum kernel_files_status kernel_files_pin_epoll_control(
    struct kernel_files *files, int64_t epfd, int64_t fd,
    struct kernel_open_file_description **epoll, struct kernel_open_file_description **target,
    int64_t *result)
{
    if (!kernel_files_is_live(files) || !result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    KERNEL_FILES_SCOPE(guard, files);
    struct kernel_open_file_description *first = lookup_locked(files, epfd);
    if (!first || first->kind == KERNEL_OPEN_FILE_KIND_PATH) {
        *result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_open_file_description *second = lookup_locked(files, fd);
    if (!second || second->kind == KERNEL_OPEN_FILE_KIND_PATH) {
        *result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    /* The table protects both descriptions. Check the target's static
     * poll capability before epfd type or membership, without calling poll. */
    if (!kernel_open_file_supports_epoll(second)) {
        *result = -KERNEL_EPERM;
        return KERNEL_FILES_STATUS_OK;
    }
    if (first->kind != KERNEL_OPEN_FILE_KIND_EPOLL || !first->epoll || first == second) {
        *result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_open_file_acquire(first) != KERNEL_OPEN_FILE_STATUS_OK)
        return KERNEL_FILES_STATUS_STATE;
    *epoll = first;
    if (kernel_open_file_acquire(second) != KERNEL_OPEN_FILE_STATUS_OK)
        return KERNEL_FILES_STATUS_STATE;
    *target = second;
    *result = 0;
    return KERNEL_FILES_STATUS_OK;
}

/* Both lookups precede user offset import. Each successful acquire is
 * returned to the caller, including the first one on a second-acquire error. */
enum kernel_files_status kernel_files_pin_pair(struct kernel_files *files,
    int64_t in_fd, int64_t out_fd, struct kernel_open_file_description **input,
    struct kernel_open_file_description **output, bool require_data, int64_t *result)
{
    KERNEL_FILES_SCOPE(guard, files);
    struct kernel_open_file_description *in=lookup_locked(files,in_fd);
    struct kernel_open_file_description *out=lookup_locked(files,out_fd);
    if (!in || !out || (require_data && (in->kind==KERNEL_OPEN_FILE_KIND_PATH ||
                                         out->kind==KERNEL_OPEN_FILE_KIND_PATH))) {
        *result=-KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_open_file_acquire(in)) return KERNEL_FILES_STATUS_STATE;
    *input=in;
    if (kernel_open_file_acquire(out)) return KERNEL_FILES_STATUS_STATE;
    *output=out;
    *result=0;
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status pin_file(
    struct kernel_files *files,
    int64_t fd,
    struct kernel_open_file_description **owner,
    uint32_t *fd_flags,
    int64_t *linux_result,
    bool require_data)
{
    struct kernel_open_file_description *description;

    if (!kernel_files_is_live(files) || owner == 0 || *owner != 0 ||
        linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    KERNEL_FILES_READ_SCOPE(guard, files);
    description = lookup_locked(files, fd);
    if (!description || (require_data && description->kind == KERNEL_OPEN_FILE_KIND_PATH)) {
        *linux_result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_open_file_acquire(description) !=
        KERNEL_OPEN_FILE_STATUS_OK) {
        return KERNEL_FILES_STATUS_STATE;
    }
    *owner = description;
    if (fd_flags) *fd_flags = files->record->slots[fd].flags;
    *linux_result = 0;
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_pin(struct kernel_files *files, int64_t fd,
    struct kernel_open_file_description **owner, int64_t *linux_result)
{
    return pin_file(files, fd, owner, NULL, linux_result, false);
}

enum kernel_files_status kernel_files_pin_data(struct kernel_files *files, int64_t fd,
    struct kernel_open_file_description **owner, int64_t *linux_result)
{
    return pin_file(files, fd, owner, NULL, linux_result, true);
}

enum kernel_files_status kernel_files_pin_exec(struct kernel_files *files, int64_t fd,
    struct kernel_open_file_description **owner, uint32_t *fd_flags,
    int64_t *linux_result)
{
    if (!fd_flags) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    /* 描述符复用或修改CLOEXEC时，文件身份和标志来自同一次表内查询。 */
    return pin_file(files, fd, owner, fd_flags, linux_result, false);
}

enum kernel_files_status kernel_files_open_console(
    struct kernel_files *files,
    int64_t fd,
    int64_t *linux_result)
{
    struct kernel_open_file_description *description = 0;
    enum kernel_open_file_status open_status;

    if (!kernel_files_is_live(files) || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if (fd < 0 || (uint64_t)fd >= files->record->statistics.capacity ||
        !kernel_files_fd_matches(files, fd, 0)) {
        *linux_result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    open_status = kernel_open_file_create_console(files->heap, &description);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        return open_status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                   ? KERNEL_FILES_STATUS_NO_MEMORY
                   : KERNEL_FILES_STATUS_STATE;
    }
    if (kernel_files_install_new_owned_at(files,
                                          (uint32_t)fd,
                                          0U,
                                          &description) !=
        KERNEL_FILES_STATUS_OK) {
        if (kernel_open_file_release(&description) !=
            KERNEL_OPEN_FILE_STATUS_OK) {
            return KERNEL_FILES_STATUS_STATE;
        }
        return KERNEL_FILES_STATUS_STATE;
    }
    *linux_result = 0;
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_open_boot_console(
    struct kernel_files *files, struct kernel_vfs_path *root,
    int64_t fd, int64_t *linux_result)
{
    if (!kernel_files_is_live(files) || !root || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (fd < 0 || (uint64_t)fd >= files->record->statistics.capacity ||
        !kernel_files_fd_matches(files, fd, 0)) {
        *linux_result = -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_vfs_stat stat;
    int result = kernel_vfs_stat_at(root, root, "/dev/console", 1, &stat);
    if (result == -KERNEL_ENOENT)
        return kernel_files_open_console(files, fd, linux_result);
    if (result) {
        *linux_result = result;
        return KERNEL_FILES_STATUS_OK;
    }
    if ((stat.mode & KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFCHR ||
        stat.rdev != UINT64_C(0x501)) {
        *linux_result = -KERNEL_ENXIO;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_open_file_description *description = 0;
    enum kernel_open_file_status open_status = kernel_open_file_create_at(
        files->heap, root, root, "/dev/console", &(const struct kernel_vfs_open_request){.flags=KERNEL_VFS_OPEN_FOLLOW}, &description, NULL, &result);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK)
        return open_status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY
            ? KERNEL_FILES_STATUS_NO_MEMORY : KERNEL_FILES_STATUS_STATE;
    if (result) {
        *linux_result = result;
        return KERNEL_FILES_STATUS_OK;
    }
    /* 启动前已有根盘 inode；标准 fd 持有它，proc 链接才有真实路径身份。 */
    description->device = kernel_char_device_lookup(stat.rdev);
    if (!description->device) __builtin_trap();
    description->kind = description->device->kind;
    description->open_flags = 2U;
    result = kernel_char_device_open(description, description->open_flags);
    if (result) {
        kernel_files_queue_description(files, description);
        (void)kernel_files_drain_file_cleanup(files);
        *linux_result = result;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_files_install_new_owned_at(files, (uint32_t)fd, 0U,
                                          &description) != KERNEL_FILES_STATUS_OK) {
        kernel_files_queue_description(files, description);
        (void)kernel_files_drain_file_cleanup(files);
        return KERNEL_FILES_STATUS_STATE;
    }
    *linux_result = 0;
    return KERNEL_FILES_STATUS_OK;
}

/* 锁内摘下槽owner；所有后端、record lock和末引用处理留在锁外。 */
static inline void clear_fd_slot_locked(struct kernel_files_record *record,
    struct kernel_file_slot *slot, uint32_t fd)
{
    slot->description = 0;
    if (slot->flags & KERNEL_FILES_FD_CLOEXEC) {
        if (!record->statistics.close_on_exec_fds) __builtin_trap();
        record->statistics.close_on_exec_fds--;
    }
    slot->flags = 0;
    if (!record->statistics.current_open_fds) __builtin_trap();
    record->statistics.current_open_fds--;
    free_fd_locked(record, fd);
}

static struct kernel_open_file_description *detach_fd_locked(
    struct kernel_files *files, uint32_t fd)
{
    struct kernel_file_slot *slot = &files->record->slots[fd];
    struct kernel_open_file_description *description = slot->description;
    if (description) clear_fd_slot_locked(files->record, slot, fd);
    return description;
}
static enum kernel_files_status release_detached(
    struct kernel_files *files, struct kernel_open_file_description *description,
    int cleanup, struct kernel_task *closing)
{
    /* FD摘除才撤通知；瞬时OFD借用的归还不会关闭登记。 */
    if(description->kind==KERNEL_OPEN_FILE_KIND_MQUEUE)
        kernel_mqueue_close_fd(description,closing);
    if (__atomic_load_n(&files->record->record_locks,__ATOMIC_ACQUIRE)) {
        struct kernel_vfs_node *node = kernel_open_file_node(description);
        if (node) {
            kernel_record_lock_release(kernel_vfs_node_record_locks(node),
                                       &files->record->record_locks, files->heap,
                                       &files->record->metadata_lock);
        }
    }
    struct kernel_open_file_description *recycled = NULL;
    enum kernel_open_file_status status =
        cleanup && !files->record->retired &&
        (description->kind == KERNEL_OPEN_FILE_KIND_REGULAR || description->kind == KERNEL_OPEN_FILE_KIND_PATH)
            ? kernel_open_file_release_recycle(&description, &recycled)
            : kernel_open_file_release(&description);
    if (recycled) kernel_files_return_cached_description(files, recycled);
    if (status == KERNEL_OPEN_FILE_STATUS_OK) return KERNEL_FILES_STATUS_OK;
    if (status != KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED || !description)
        return KERNEL_FILES_STATUS_STATE;
    if (cleanup) {
        enum kernel_files_status result = cleanup_description(files, description);
        if (result == KERNEL_FILES_STATUS_OK) return result;
        if (result != KERNEL_FILES_STATUS_CLEANUP_REQUIRED) return KERNEL_FILES_STATUS_STATE;
    }
    kernel_files_queue_description(files, description);
    return KERNEL_FILES_STATUS_OK;
}
static enum kernel_files_status dup_from(struct kernel_files *files,
    int64_t oldfd, uint32_t minimum, bool explicit_minimum,
    uint32_t flags, int64_t *result)
{
    struct kernel_files_record *record=files->record;
    for (;;) {
        uint32_t needed;
        {
            KERNEL_FILES_SCOPE(guard, files);
            struct kernel_open_file_description *source=lookup_locked(files, oldfd);
            if (!source) { *result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK; }
            /* Only fcntl supplies a lower bound. With a zero limit, dup
             * exhausts the table (EMFILE) rather than rejecting an argument. */
            if (explicit_minimum && (minimum >= files->nofile_limit ||
                                     minimum >= KERNEL_FILES_MAX_CAPACITY)) {
                *result=-KERNEL_EINVAL; return KERNEL_FILES_STATUS_OK;
            }
            uint32_t upper=record->statistics.capacity;
            if (files->nofile_limit < upper) upper=files->nofile_limit;
            uint32_t fd=record->next_fd;
            if (minimum > fd) fd=find_empty_locked(record, minimum, upper);
            if (fd < upper) {
                if (kernel_open_file_acquire(source)) __builtin_trap();
                enum kernel_files_status status=kernel_files_install_owned_locked(files, fd, flags, &source);
                if (status) __builtin_trap();
                *result=fd; return KERNEL_FILES_STATUS_OK;
            }
            if (fd >= files->nofile_limit || fd >= KERNEL_FILES_MAX_CAPACITY) {
                *result=-KERNEL_EMFILE; return KERNEL_FILES_STATUS_OK;
            }
            needed=fd+1;
        }
        enum kernel_files_status status=ensure_slot_capacity(files, needed, result);
        if (status || *result) return status;
    }
}

enum kernel_files_status kernel_files_find_two_free_fds(
    struct kernel_files *files, uint32_t *first, uint32_t *second, int64_t *result)
{
    int value;
    enum kernel_files_status status=kernel_files_find_free_fd(files, first, &value);
    if (status) return status;
    if (!value) {
        status=kernel_files_find_free_fd(files, second, &value);
        if (status || value) {
            struct kernel_files_fd_reservation reservation={files,*first};
            kernel_files_cancel_reservation(&reservation);
        }
    }
    if (!status) *result=value;
    return status;
}

enum kernel_files_status kernel_files_release_uninstalled_description(
    struct kernel_files *files,
    struct kernel_open_file_description **owner)
{
    enum kernel_open_file_status status;

    if (owner == 0 || *owner == 0) {
        return KERNEL_FILES_STATUS_OK;
    }
    status = kernel_open_file_release(owner);
    if (status == KERNEL_OPEN_FILE_STATUS_OK) {
        return KERNEL_FILES_STATUS_OK;
    }
    if (status == KERNEL_OPEN_FILE_STATUS_CLEANUP_REQUIRED &&
        *owner != 0) {
        kernel_files_queue_description(files, *owner);
        *owner = 0;
        return KERNEL_FILES_STATUS_CLEANUP_REQUIRED;
    }
    return KERNEL_FILES_STATUS_STATE;
}

enum kernel_files_status kernel_files_pipe2(
    struct kernel_files *files,
    struct kernel_mm *mm,
    uint64_t user_pipefd,
    uint64_t flags,
    int64_t *linux_result)
{
    struct kernel_pipe *pipe = 0;
    struct kernel_open_file_description *read_description = 0;
    struct kernel_open_file_description *write_description = 0;
    uint32_t read_fd = 0U;
    uint32_t write_fd = 0U;
    uint32_t fd_flags;
    int64_t result;
    int32_t pair[2];
    size_t copied = 0U;
    enum kernel_pipe_status pipe_status;
    enum kernel_open_file_status open_status;
    enum kernel_files_status status;
    enum kernel_uaccess_status access_status;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    if ((flags & ~(KERNEL_FILES_O_CLOEXEC | KERNEL_FILES_O_NONBLOCK | KERNEL_FILES_O_DIRECT)) !=
        0U) {
        *linux_result = -KERNEL_EINVAL;
        return KERNEL_FILES_STATUS_OK;
    }
    if (kernel_user_range_check(user_pipefd, sizeof(pair)) !=
        KERNEL_UACCESS_STATUS_OK) {
        *linux_result = -KERNEL_EFAULT;
        return KERNEL_FILES_STATUS_OK;
    }
    pipe_status = kernel_pipe_create(files->heap, &pipe);
    if (pipe_status != KERNEL_PIPE_STATUS_OK) {
        *linux_result = pipe_status == KERNEL_PIPE_STATUS_NO_MEMORY
                            ? -KERNEL_ENFILE
                            : -KERNEL_EIO;
        return KERNEL_FILES_STATUS_OK;
    }
    open_status = kernel_open_file_create_pipe(files->heap,
                                               pipe,
                                               KERNEL_PIPE_ENDPOINT_READ,
                                               flags & KERNEL_FILES_O_NONBLOCK,
                                               &read_description);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        status = kernel_files_release_uninstalled_description(files, &read_description);
        (void)kernel_pipe_destroy_unowned(pipe);
        if (status != KERNEL_FILES_STATUS_OK) {
            return status;
        }
        *linux_result = open_status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                            ? -KERNEL_ENOMEM
                            : -KERNEL_EIO;
        return KERNEL_FILES_STATUS_OK;
    }
    open_status = kernel_open_file_create_pipe(files->heap,
                                               pipe,
                                               KERNEL_PIPE_ENDPOINT_WRITE,
                                               flags & (KERNEL_FILES_O_NONBLOCK | KERNEL_FILES_O_DIRECT),
                                               &write_description);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        enum kernel_files_status write_cleanup_status;
        enum kernel_files_status read_cleanup_status;

        write_cleanup_status = kernel_files_release_uninstalled_description(
            files,
            &write_description);
        read_cleanup_status = kernel_files_release_uninstalled_description(
            files,
            &read_description);
        status = write_cleanup_status != KERNEL_FILES_STATUS_OK
                     ? write_cleanup_status
                     : read_cleanup_status;
        /* The first endpoint owns the last pipe reference here.  Do not
         * touch the pipe after the read description is released. */
        *linux_result = open_status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                            ? -KERNEL_ENOMEM
                            : -KERNEL_EIO;
        return status;
    }
    status = kernel_files_find_two_free_fds(files, &read_fd, &write_fd, &result);
    if (status != KERNEL_FILES_STATUS_OK || result != 0) {
        enum kernel_files_status cleanup_status;

        cleanup_status = kernel_files_release_uninstalled_description(files,
                                                          &write_description);
        {
            enum kernel_files_status read_cleanup_status =
                kernel_files_release_uninstalled_description(files, &read_description);

            if (cleanup_status == KERNEL_FILES_STATUS_OK) {
                cleanup_status = read_cleanup_status;
            }
        }
        if (cleanup_status != KERNEL_FILES_STATUS_OK) {
            return cleanup_status;
        }
        if (status == KERNEL_FILES_STATUS_OK) *linux_result = result;
        return status;
    }

    struct kernel_files_fd_reservation read_res __attribute__((cleanup(kernel_files_cancel_reservation)))={files,read_fd};
    struct kernel_files_fd_reservation write_res __attribute__((cleanup(kernel_files_cancel_reservation)))={files,write_fd};
    fd_flags = flags & KERNEL_FILES_O_CLOEXEC ? KERNEL_FILES_FD_CLOEXEC : 0;
    pair[0]=(int32_t)read_fd; pair[1]=(int32_t)write_fd;
    access_status=kernel_copy_to_user(mm,user_pipefd,pair,sizeof(pair),&copied);
    if (access_status!=KERNEL_UACCESS_STATUS_OK || copied!=sizeof(pair)) {
        kernel_files_release_uninstalled_description(files,&write_description);
        kernel_files_release_uninstalled_description(files,&read_description);
        *linux_result=-KERNEL_EFAULT;
        return KERNEL_FILES_STATUS_OK;
    }
    status=kernel_files_install_pair_reserved(&read_res,&write_res,fd_flags,
        &read_description,&write_description);
    if (status) __builtin_trap();
    *linux_result = 0;
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_dup(
    struct kernel_files *files, int64_t oldfd, int64_t *result)
{
    if (!kernel_files_is_live(files) || !result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    return dup_from(files, oldfd, 0, false, 0, result);
}
int kernel_files_receive_replace(struct kernel_files *files,
    struct kernel_open_file_description **owner,uint32_t fd,unsigned flags)
{
    if (fd>=files->nofile_limit || fd>=KERNEL_FILES_MAX_CAPACITY) return -KERNEL_EBADF;
    int64_t result=0;
    enum kernel_files_status status=ensure_slot_capacity(files,fd+1,&result);
    if (status || result) return status ? -KERNEL_EIO : (int)result;
    struct kernel_open_file_description *replaced;
    {
        KERNEL_FILES_SCOPE(guard,files);
        if (files->record->slots[fd].flags&KERNEL_FILES_FD_RESERVED) return -KERNEL_EBUSY;
        replaced=detach_fd_locked(files,fd);
        if (kernel_files_install_owned_locked(files,fd,flags,owner)) __builtin_trap();
    }
    if (replaced && release_detached(files,replaced,0,kernel_task_current())) return -KERNEL_EIO;
    return (int)fd;
}
enum kernel_files_status kernel_files_dup3(
    struct kernel_files *files, int64_t oldfd, int64_t newfd, uint64_t flags, int64_t *result)
{
    if (!kernel_files_is_live(files) || !result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (oldfd == newfd || (flags & ~LINUX_O_CLOEXEC)) { *result=-KERNEL_EINVAL; return KERNEL_FILES_STATUS_OK; }
    if (newfd<0 || (uint64_t)newfd>=files->nofile_limit || (uint64_t)newfd>=KERNEL_FILES_MAX_CAPACITY) {
        *result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK;
    }
    { KERNEL_FILES_SCOPE(guard, files);
      if (!lookup_locked(files, oldfd)) { *result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK; } }
    enum kernel_files_status status=ensure_slot_capacity(files, (uint32_t)newfd+1, result);
    if (status || *result) return status;
    struct kernel_open_file_description *replaced;
    {
        KERNEL_FILES_SCOPE(guard, files);
        struct kernel_open_file_description *source=lookup_locked(files, oldfd);
        if (!source) { *result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK; }
        if (files->record->slots[newfd].flags & KERNEL_FILES_FD_RESERVED) {
            *result=-KERNEL_EBUSY; return KERNEL_FILES_STATUS_OK;
        }
        if (kernel_open_file_acquire(source)) __builtin_trap();
        replaced=detach_fd_locked(files, (uint32_t)newfd);
        if (kernel_files_install_owned_locked(files, (uint32_t)newfd,
            flags & LINUX_O_CLOEXEC ? KERNEL_FILES_FD_CLOEXEC : 0, &source)) __builtin_trap();
    }
    if (replaced && release_detached(files, replaced, 0, kernel_task_current())) return KERNEL_FILES_STATUS_STATE;
    *result=newfd; return KERNEL_FILES_STATUS_OK;
}
enum kernel_files_status kernel_files_dup2(
    struct kernel_files *files, int64_t oldfd, int64_t newfd, int64_t *result)
{
    if (!kernel_files_is_live(files) || !result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (oldfd==newfd) {
        KERNEL_FILES_SCOPE(guard, files);
        *result=lookup_locked(files, oldfd) ? newfd : -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    return kernel_files_dup3(files, oldfd, newfd, 0, result);
}
enum kernel_files_status kernel_files_memfd(struct kernel_files *files,const char *name,
    uint32_t flags,int64_t *result)
{
    uint32_t fd; int error;
    enum kernel_files_status status=kernel_files_find_free_fd(files,&fd,&error);
    if (status) return status;
    if (error) { *result=error; return KERNEL_FILES_STATUS_OK; }
    KERNEL_FILES_RESERVATION_SCOPE(reservation);
    reservation.files=files;reservation.fd=fd;
    struct kernel_open_file_description *file=NULL;
    error=kernel_open_file_create_memfd(files,name,flags,&file);
    if (error) { *result=error; return KERNEL_FILES_STATUS_OK; }
    kernel_files_install_reserved(&reservation,
        (flags&KERNEL_MFD_CLOEXEC) ? KERNEL_FILES_FD_CLOEXEC : 0,&file);
    *result=fd;
    return KERNEL_FILES_STATUS_OK;
}

static inline int64_t read_fd_flags(struct kernel_files *files, int64_t fd, uint64_t command)
{
    struct kernel_open_file_description *file=lookup_locked(files,fd);
    if (!file) return -KERNEL_EBADF;
    if (command==KERNEL_FILES_F_GETFL) return kernel_open_file_owned_flags(file);
    if (command==KERNEL_FILES_F_CREATED_QUERY) return file->created_name;
    return !!(files->record->slots[fd].flags & KERNEL_FILES_FD_CLOEXEC);
}

static inline int64_t file_flags(struct kernel_files *files,int64_t fd,uint64_t command,bool current)
{
    /* Only the executing owner can replace slots of its private table.
     * A remote F_SETFL through an alias still uses the atomic flag word. */
    if (current && __atomic_load_n(&files->record->references,__ATOMIC_ACQUIRE)==1U)
        return read_fd_flags(files,fd,command);
    FILE_SLOT_SCOPE(guard,files);
    return read_fd_flags(files,fd,command);
}

int64_t kernel_files_current_flags(struct kernel_files *files,uint32_t fd,uint32_t command)
{
    if (files->state!=KERNEL_FILES_LIVE) return -KERNEL_EBADF;
    return file_flags(files,fd,command,true);
}

enum kernel_files_status kernel_files_fcntl(
    struct kernel_files *files, int64_t fd, uint64_t command, uint64_t argument, int64_t *result)
{
    if (!kernel_files_is_live(files) || !result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (command==KERNEL_FILES_F_GETFL || command==KERNEL_FILES_F_GETFD ||
        command==KERNEL_FILES_F_CREATED_QUERY) {
        struct kernel_task *task=arch_current_thread_get();
        *result=file_flags(files,fd,command,task && files==&task->files && task->arch.user_mode==1U);
        return KERNEL_FILES_STATUS_OK;
    }
    if (command==KERNEL_FILES_F_DUPFD || command==KERNEL_FILES_F_DUPFD_CLOEXEC) {
        return dup_from(files, fd, (uint32_t)argument, true,
            command==KERNEL_FILES_F_DUPFD_CLOEXEC ? KERNEL_FILES_FD_CLOEXEC : 0, result);
    }
    if (command==KERNEL_FILES_F_SETLEASE || command==KERNEL_FILES_F_GETLEASE) {
        KERNEL_FILES_PIN_SCOPE(pin);
        struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
        unsigned type=(uint32_t)argument;
        if (!file || file->kind==KERNEL_OPEN_FILE_KIND_PATH) *result=-KERNEL_EBADF;
        else if (command==KERNEL_FILES_F_GETLEASE) *result=kernel_vfs_lease_get(&file->file);
        else if (file->kind != KERNEL_OPEN_FILE_KIND_REGULAR ||
                 type>KERNEL_LEASE_UNLOCK ||
                 (kernel_open_file_mode(file)&KERNEL_VFS_S_IFMT)!=KERNEL_VFS_S_IFREG)
            *result=-KERNEL_EINVAL;
        else {
            struct kernel_file_lease *record=type==KERNEL_LEASE_UNLOCK ?
                NULL : kernel_open_file_async_lease_prepare(file);
            *result=type!=KERNEL_LEASE_UNLOCK && !record ? -KERNEL_ENOMEM :
                kernel_vfs_lease_set(&file->file,type,(int)fd,record);
        }
        return KERNEL_FILES_STATUS_OK;
    }
    if (command==KERNEL_FILES_F_ADD_SEALS || command==KERNEL_FILES_F_GET_SEALS) {
        KERNEL_FILES_PIN_SCOPE(pin);
        struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
        int add=command==KERNEL_FILES_F_ADD_SEALS;
        uint32_t seals=(uint32_t)argument;
        if (!file || file->kind==KERNEL_OPEN_FILE_KIND_PATH) *result=-KERNEL_EBADF;
        else if (add && !kernel_open_file_writable(file)) *result=-KERNEL_EPERM;
        else if (add && (seals&~KERNEL_SEAL_ALL)) *result=-KERNEL_EINVAL;
        else *result=kernel_tmpfs_file_seals(&file->file,add,seals);
        return KERNEL_FILES_STATUS_OK;
    }
    if(command==1031U || command==1032U) {
        KERNEL_FILES_PIN_SCOPE(pin);
        struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
        if(!file || file->kind!=KERNEL_OPEN_FILE_KIND_PIPE) {*result=-KERNEL_EBADF;return 0;}
        *result=kernel_pipe_capacity(file->pipe,(int)command,argument);
        return 0;
    }
    if (command==KERNEL_FILES_F_SETFL) {
        KERNEL_FILES_PIN_SCOPE(pin);
        struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
        if(!file || file->kind==KERNEL_OPEN_FILE_KIND_PATH)*result=-KERNEL_EBADF;
        else if (((argument^kernel_open_file_flags(file))&KERNEL_FILES_O_APPEND) &&
            file->file.private_data && !kernel_vfs_file_noappend_allowed(&file->file)) *result=-KERNEL_EPERM;
        else if((argument&KERNEL_FILES_O_NOATIME) && !(kernel_open_file_flags(file)&KERNEL_FILES_O_NOATIME) &&
            !kernel_open_file_noatime_allowed(file))*result=-KERNEL_EPERM;
        else if((argument&KERNEL_FILES_O_DIRECT) && file->kind!=KERNEL_OPEN_FILE_KIND_BLOCK &&
            file->kind!=KERNEL_OPEN_FILE_KIND_PIPE &&
            !kernel_vfs_direct_alignment(&file->file))
            *result=-KERNEL_EINVAL;
        else *result=kernel_open_file_async_flags(file,(int)fd,(uint32_t)argument);
        return 0;
    }
    if ((command>=KERNEL_FILES_F_SETOWN && command<=KERNEL_FILES_F_GETSIG) ||
        command==KERNEL_FILES_F_SETOWN_EX || command==KERNEL_FILES_F_GETOWN_EX) {
        KERNEL_FILES_PIN_SCOPE(pin);
        struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
        if (!file || file->kind==KERNEL_OPEN_FILE_KIND_PATH) *result=-KERNEL_EBADF;
        else {
            const struct kernel_mm *mm=NULL;
            if (command==KERNEL_FILES_F_SETOWN_EX || command==KERNEL_FILES_F_GETOWN_EX)
                (void)kernel_task_mm_borrow(kernel_task_current(),&mm);
            *result=kernel_open_file_async_fcntl(file,(unsigned)command,argument,(struct kernel_mm *)mm);
        }
        return 0;
    }
    KERNEL_FILES_SCOPE(guard, files);
    struct kernel_open_file_description *source=lookup_locked(files, fd);
    if (!source) { *result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK; }
    if (command==KERNEL_FILES_F_DUPFD_QUERY) {
        struct kernel_open_file_description *other=lookup_locked(files,(int32_t)argument);
        *result=other ? source==other : -KERNEL_EBADF;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_file_slot *slot=&files->record->slots[fd];
    if (source->kind==KERNEL_OPEN_FILE_KIND_PATH && command!=KERNEL_FILES_F_SETFD) {
        *result=-KERNEL_EBADF; return KERNEL_FILES_STATUS_OK;
    }
    switch (command) {
    case KERNEL_FILES_F_SETFD: {
        uint32_t flags=argument & 1 ? KERNEL_FILES_FD_CLOEXEC : 0;
        if (flags && !slot->flags) files->record->statistics.close_on_exec_fds++;
        if (!flags && slot->flags) files->record->statistics.close_on_exec_fds--;
        slot->flags=flags; *result=0; break;
    }
    default: *result=-KERNEL_EINVAL; break;
    }
    return KERNEL_FILES_STATUS_OK;
}

static enum kernel_files_status close_fd(
    struct kernel_files *files, int64_t fd, int allow_ring, int64_t *linux_result)
{
    if (!kernel_files_is_live(files) || !linux_result)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    struct kernel_open_file_description *description;
    {
        FILE_SLOT_SCOPE(guard, files);
        struct kernel_files_record *record = files->record;
        bool collecting = kernel_files_io_statistics_enabled();
        if (collecting) record->statistics.close_calls++;
        struct kernel_file_slot *slot = (uint64_t)fd < record->statistics.capacity ?
            &record->slots[fd] : NULL;
        description = slot ? slot->description : NULL;
        if (!description || (!allow_ring && description->kind == KERNEL_OPEN_FILE_KIND_IO_URING)) {
            if (collecting) record->statistics.close_failures++;
            *linux_result = -KERNEL_EBADF;
            return KERNEL_FILES_STATUS_OK;
        }
        clear_fd_slot_locked(record, slot, (uint32_t)fd);
    }
    *linux_result = description->kind == KERNEL_OPEN_FILE_KIND_BLOCK ?
        kernel_block_file_flush_writes(description) : 0;
    struct kernel_task *closing=description->kind==KERNEL_OPEN_FILE_KIND_MQUEUE ?
        kernel_task_current() : NULL;
    return release_detached(files, description, 1, closing);
}

enum kernel_files_status kernel_files_close(
    struct kernel_files *files, int64_t fd, int64_t *linux_result)
{
    return close_fd(files, fd, 1, linux_result);
}

enum kernel_files_status kernel_files_uring_close(
    struct kernel_files *files, int64_t fd, int64_t *linux_result)
{
    return close_fd(files, fd, 0, linux_result);
}

enum fd_range_operation { FD_RANGE_CLOSE, FD_RANGE_CLOSE_ON_EXEC, FD_RANGE_SET_CLOEXEC };

/* Bound slot visits per acquisition. The detached descriptions belong to
 * the batch until their close callbacks and reference releases finish. */
static enum kernel_files_status change_fd_range(struct kernel_files *files,
    uint32_t first, uint32_t last, enum fd_range_operation operation,
    struct kernel_task *closing)
{
    enum { FD_BATCH = 16 };
    uint32_t cursor = first;
    for (;;) {
        struct kernel_open_file_description *batch[FD_BATCH];
        unsigned count = 0;
        {
            KERNEL_FILES_SCOPE(guard, files);
            struct kernel_files_record *record = files->record;
            uint32_t upper = record->statistics.capacity;
            if (last < upper) upper = last + 1U;
            if (cursor >= upper ||
                (operation == FD_RANGE_CLOSE_ON_EXEC && !record->statistics.close_on_exec_fds))
                break;
            for (unsigned visited = 0; visited < FD_BATCH; visited++) {
                uint32_t fd = find_occupied_locked(record, cursor, upper);
                cursor = fd;
                if (fd == upper) break;
                cursor++;
                struct kernel_file_slot *slot = &record->slots[fd];
                if (operation == FD_RANGE_SET_CLOEXEC) {
                    /* A reservation keeps the mark if installation succeeds. */
                    if (!(slot->flags & KERNEL_FILES_FD_CLOEXEC)) {
                        slot->flags |= KERNEL_FILES_FD_CLOEXEC;
                        if (slot->description) files->record->statistics.close_on_exec_fds++;
                    }
                } else if (slot->description &&
                    (operation == FD_RANGE_CLOSE || (slot->flags & KERNEL_FILES_FD_CLOEXEC))) {
                    batch[count++] = detach_fd_locked(files, fd);
                }
            }
        }
        for (unsigned i = 0; i < count; i++) {
            enum kernel_files_status status = release_detached(files, batch[i], 0, closing);
            if (status != KERNEL_FILES_STATUS_OK) return status;
        }
    }
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_close_range(struct kernel_files *files,
    uint32_t first, uint32_t last, int cloexec, struct kernel_task *closing)
{
    return change_fd_range(files, first, last,
        cloexec ? FD_RANGE_SET_CLOEXEC : FD_RANGE_CLOSE, closing);
}

enum kernel_files_status kernel_files_close_on_exec(struct kernel_files *files)
{
    if (!kernel_files_is_live(files)) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (change_fd_range(files, 0, UINT32_MAX, FD_RANGE_CLOSE_ON_EXEC, kernel_task_current()))
        __builtin_trap();
    return kernel_files_drain_file_cleanup(files);
}

unsigned kernel_files_collect_io_statistics;

void kernel_files_enable_io_statistics(void)
{
    __atomic_store_n(&kernel_files_collect_io_statistics, 1, __ATOMIC_RELAXED);
}

void kernel_files_get_statistics(
    const struct kernel_files *files,
    struct kernel_files_statistics *statistics)
{
    if (files == 0 || statistics == 0 ||
        (files->state != KERNEL_FILES_LIVE &&
         files->state != KERNEL_FILES_CLEANUP)) {
        return;
    }
    if (files->record == 0) {
        return;
    }
    KERNEL_FILES_SCOPE(guard, files);
    const struct kernel_files_statistics *source=&files->record->statistics;
    const uint64_t *counters=(const void *)source;
    uint64_t *output=(void *)statistics;
    for (size_t i=0;i<offsetof(struct kernel_files_statistics,current_open_fds)/sizeof(*counters);i++)
        output[i]=__atomic_load_n(&counters[i],__ATOMIC_RELAXED);
    statistics->current_open_fds=source->current_open_fds;
    statistics->peak_open_fds=source->peak_open_fds;
    statistics->close_on_exec_fds=source->close_on_exec_fds;
    statistics->capacity=source->capacity;
}

enum kernel_files_status kernel_files_release_for_task(struct kernel_files *files,struct kernel_task *closing)
{
    if (!files) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if ((files->state!=KERNEL_FILES_LIVE && files->state!=KERNEL_FILES_CLEANUP) ||
        !files->heap || !files->record) return KERNEL_FILES_STATUS_STATE;
    {
        KERNEL_FILES_SCOPE(guard, files);
        struct kernel_files_record *record=files->record;
        uint32_t references = __atomic_load_n(&record->references, __ATOMIC_RELAXED);
        if (files->state==KERNEL_FILES_LIVE) {
            if (!references || record->retired) __builtin_trap();
            /* A sole owner may read its slots without the table lock. Publish
             * the departing owner's earlier slot changes before that lookup. */
            __atomic_store_n(&record->references, references - 1U, __ATOMIC_RELEASE);
            if (references > 1U) {
                finish_files(files, KERNEL_FILES_RELEASED);
                return KERNEL_FILES_STATUS_OK;
            }
            record->retired=1;
            files->state=KERNEL_FILES_CLEANUP;
        } else if (references || !record->retired) __builtin_trap();
    }
    if (change_fd_range(files, 0, UINT32_MAX, FD_RANGE_CLOSE, closing))
        __builtin_trap();
    enum kernel_files_status status=kernel_files_drain_file_cleanup(files);
    if (status) return status;
    while (files->record->cached_description)
        kernel_heap_release(files->heap, pop_description(files->record));
    if (files->record->statistics.capacity != FORK_INLINE_SLOTS)
        kernel_heap_release(files->heap, files->record->slots);
    if (files->record->bits != files->record->inline_bits)
        kernel_heap_release(files->heap, files->record->bits);
    kernel_heap_release(files->heap, files->record);
    finish_files(files, KERNEL_FILES_RELEASED);
    return KERNEL_FILES_STATUS_OK;
}

/* Most callers close their own table; stopped-task teardown supplies its owner. */
enum kernel_files_status kernel_files_release(struct kernel_files *files)
{ return kernel_files_release_for_task(files,kernel_task_current()); }
