#include <kernel/irq.h>
#include <kernel/credentials.h>
#include "block_file_internal.h"
#include "open_file_internal.h"
#include "uaccess_iov_internal.h"
#include <kernel/accounting.h>
#include <kernel/errno.h>
#include <kernel/heap.h>
#include <kernel/page.h>
#include <kernel/loop.h>
#include <kernel/task.h>
#include <kernel/uaccess.h>

#define BLOCK_OPEN_EXCLUSIVE 0200U
#define BLOCK_OPEN_NONBLOCK 04000U

static int block_error(enum kernel_block_status status)
{
    switch (status) {
    case KERNEL_BLOCK_STATUS_OK: return 0;
    case KERNEL_BLOCK_STATUS_NO_MEMORY: return -KERNEL_ENOMEM;
    case KERNEL_BLOCK_STATUS_OUT_OF_RANGE: return -KERNEL_ENOSPC;
    case KERNEL_BLOCK_STATUS_UNSUPPORTED: return -KERNEL_EOPNOTSUPP;
    case KERNEL_BLOCK_STATUS_READ_ONLY: return -KERNEL_EPERM;
    case KERNEL_BLOCK_STATUS_INVALID: return -KERNEL_EINVAL;
    default: return -KERNEL_EIO;
    }
}

static int block_write_aligned(struct kernel_block_device *device, uint64_t offset,
    const void *buffer, size_t size, size_t *completed)
{
    int error = block_error(kernel_block_write_at(device, offset, buffer, size));
    if (!error) {
        *completed = size;
        kernel_task_account_write(size);
    }
    return error;
}

static struct kernel_block_write_window *block_write_window(struct kernel_open_file_description *file,
    uint32_t flags)
{
    if (flags & (KERNEL_FILES_O_DIRECT | KERNEL_FILES_O_DSYNC)) return NULL;
    struct kernel_block_write_window *window = __atomic_load_n(&file->block_window, __ATOMIC_ACQUIRE);
    if (window) return window;
    size_t bytes = kernel_block_raw_window_bytes(file->block);
    if (bytes <= sizeof(*window) + kernel_block_logical_size(file->block)) return NULL;
    int exclusive = !!(__atomic_load_n(&file->open_flags, __ATOMIC_RELAXED) & BLOCK_OPEN_EXCLUSIVE);
    if ((!exclusive && kernel_block_claimed(file->block)) ||
        kernel_heap_allocate(file->heap, bytes, (void **)&window))
        return NULL;
    *window = (struct kernel_block_write_window){.device=file->block, .capacity=bytes - sizeof(*window),
        .exclusive=exclusive};
    struct kernel_block_write_window *other = NULL;
    if (__atomic_compare_exchange_n(&file->block_window, &other, window, 0,
            __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) return window;
    kernel_heap_release(file->heap, window);
    return other;
}

int kernel_block_file_open(struct kernel_open_file_description *file, uint64_t number, uint32_t flags)
{
    int initialized = kernel_loop_initialize(file->heap);
    if (initialized) return initialized;
    struct kernel_block_device *device = kernel_block_get(number);
    if (!device) return -KERNEL_ENXIO;
    int error = 0;
    if ((flags & (BLOCK_OPEN_EXCLUSIVE | BLOCK_OPEN_NONBLOCK)) == BLOCK_OPEN_EXCLUSIVE) {
        KERNEL_IRQ_SCOPE(irq);
        while (__atomic_load_n(&device->final_drains, __ATOMIC_ACQUIRE)) {
            enum kernel_wait_wake_reason reason;
            if (KERNEL_WAIT_RECHECK(&device->drain_done, 0, KERNEL_WAIT_INTERRUPTIBLE, &reason,
                    __atomic_load_n(&device->final_drains, __ATOMIC_ACQUIRE))) __builtin_trap();
            if (reason == KERNEL_WAIT_SIGNALLED) { error = -KERNEL_EINTR; break; }
        }
    }
    /* Recheck the actual claim even after a drain: it can fail or another
     * opener may have acquired the device before we resumed. */
    if (!error) error = kernel_block_open(device, file, flags);
    if (!error) { file->block = device; file->kind = KERNEL_OPEN_FILE_KIND_BLOCK; }
    kernel_block_put(device);
    return error;
}
void kernel_block_file_close(struct kernel_open_file_description *file)
{
    if (!file->block) return;
    struct kernel_block_device *device = file->block;
    if (file->block_window) {
        kernel_block_drain_window(file->block_window, 1);
        kernel_heap_release(file->heap, file->block_window);
        file->block_window = NULL;
    }
    file->block = 0;
    kernel_block_close(device, file, file->open_flags);
}
int kernel_block_file_flush_writes(struct kernel_open_file_description *file)
{
    struct kernel_block_write_window *window = __atomic_load_n(&file->block_window, __ATOMIC_ACQUIRE);
    if (!window) return 0;
    KERNEL_SERVICE_SCOPE(service);
    return block_error(kernel_block_drain_window(window, 0));
}
int kernel_block_file_sync(struct kernel_open_file_description *file)
{ KERNEL_SERVICE_SCOPE(service); return block_error(kernel_block_flush_raw(file->block)); }

int kernel_block_file_fallocate(struct kernel_open_file_description *file,
    unsigned mode, uint64_t offset, uint64_t length)
{
    if ((mode & ~KERNEL_VFS_FALLOC_KEEP_SIZE) != KERNEL_VFS_FALLOC_ZERO_RANGE)
        return -KERNEL_EOPNOTSUPP;
    KERNEL_SERVICE_SCOPE(service);
    struct kernel_block_device *device = file->block;
    /* Exclude a live filesystem and new mounts while the range bypasses
     * filesystem writeback. An exclusive open already owns the claim. */
    int claim = !(file->open_flags & BLOCK_OPEN_EXCLUSIVE);
    int result = claim ? kernel_block_claim(device, file) : 0;
    if (result) return result;
    result = block_error(kernel_block_zero_range(device, offset, length,
        mode & KERNEL_VFS_FALLOC_KEEP_SIZE));
    if (claim) kernel_block_release_claim(device, file);
    if (!result && (kernel_open_file_flags(file) & KERNEL_FILES_O_DSYNC))
        result = kernel_block_file_sync(file);
    return result;
}

/* The OFD owns the device. Each backend request borrows only kernel memory;
 * user faults cannot leave DMA pointed at a user page or a freed staging area. */
enum kernel_files_status kernel_block_file_io(struct kernel_open_file_description *file,
    struct kernel_mm *mm, const struct kernel_uaccess_iovec *iov, size_t iov_count,
    uint64_t count, int writing, int positioned, uint64_t offset, int64_t *result)
{
    struct kernel_block_device *device = file->block;
    struct kernel_block_device *disk = device->parent ? device->parent : device;
    KERNEL_SERVICE_SCOPE_IF(service, !disk->raw_io_local);
    KERNEL_LOCK_SCOPE(position);
    if (!positioned) kernel_mutex_lock(&file->offset_lock, &position);
    if ((writing && !kernel_open_file_writable(file)) ||
        (!writing && !kernel_open_file_readable(file))) { *result = -KERNEL_EBADF; return 0; }
    if (!count) { *result = 0; return 0; }
    if (writing && kernel_block_read_only(device)) { *result = -KERNEL_EPERM; return 0; }
    if (!positioned) offset = file->offset;
    uint64_t capacity = __atomic_load_n(&device->capacity_bytes, __ATOMIC_ACQUIRE);
    if (offset >= capacity) { *result = writing ? -KERNEL_ENOSPC : 0; return 0; }
    if (count > capacity - offset) count = capacity - offset;
    if (count > KERNEL_FILES_MAX_RW_COUNT) count = KERNEL_FILES_MAX_RW_COUNT;
    size_t sector = kernel_block_logical_size(device);
    if (!sector || sector > SIZE_MAX - BOAROS_PAGE_SIZE) { *result = -KERNEL_EINVAL; return 0; }
    uint32_t flags = kernel_open_file_flags(file);
    int direct = !!(flags & KERNEL_FILES_O_DIRECT);
    if (direct) {
        if (!kernel_block_user_dio_alignment(sector) || offset % sector || count % sector) {
            *result = -KERNEL_EINVAL;
            return 0;
        }
        uint64_t remaining = count;
        for (size_t i = 0; i < iov_count && remaining; ++i) {
            uint64_t length = iov[i].length < remaining ? iov[i].length : remaining;
            if (length && (iov[i].base % sector || length % sector)) {
                *result = -KERNEL_EINVAL; return 0;
            }
            remaining -= length;
        }
    }
    unsigned char *buffer = 0;
    const size_t window = count < BOAROS_PAGE_SIZE ? (size_t)count : BOAROS_PAGE_SIZE;
    struct kernel_task_io_buffer scratch = {0};
    if (direct && !writing && disk->raw_io_local) {
        /* Reuse one page-aligned window for synchronous reads by this task. */
        if (kernel_task_io_buffer_acquire(&scratch, mm->allocator)) {
            *result = -KERNEL_ENOMEM;
            return KERNEL_FILES_STATUS_OK;
        }
        buffer = scratch.data;
    } else {
        enum kernel_heap_status allocation = kernel_heap_allocate(file->heap,
            window + (direct ? 0 : sector), (void **)&buffer);
        if (allocation) {
            if (allocation != KERNEL_HEAP_STATUS_EMPTY) return KERNEL_FILES_STATUS_STATE;
            *result = -KERNEL_ENOMEM;
            return KERNEL_FILES_STATUS_OK;
        }
    }
    struct kernel_block_write_window *write_window = writing ? block_write_window(file, flags) : NULL;
    struct kernel_uaccess_iov_cursor cursor = {iov, iov_count, 0, 0};
    uint64_t total = 0;
    int error = 0;
    enum kernel_files_status status = KERNEL_FILES_STATUS_OK;
    while (total < count) {
        size_t amount = count - total < window ? count - total : window;
        size_t within = direct ? 0 : (offset + total) % sector;
        /* Keep an unaligned head or tail separate from the full sectors. */
        if (!direct) {
            if (within) {
                size_t boundary = sector - within;
                if (amount > boundary) amount = boundary;
            } else if (amount >= sector) {
                amount -= amount % sector;
            }
        }
        size_t copied = 0, completed = 0;
        enum kernel_uaccess_status access = KERNEL_UACCESS_STATUS_OK;
        if (writing) {
            access = kernel_copy_from_user_iov(mm, &cursor, buffer, amount, &copied);
            /* Faulting direct writes must not turn an incomplete source sector
             * into a read/modify/write. Submit only the complete copied prefix.
             * The bounded staging buffer is not a cache and retains no user
             * mapping or DMA ownership after the synchronous request. */
            size_t accepted = direct ? copied - copied % sector : copied;
            if (accepted && (direct || (!within && accepted % sector == 0))) {
                enum kernel_block_status pending = write_window ?
                    kernel_block_buffer_write(write_window, offset + total, buffer, accepted) :
                    KERNEL_BLOCK_STATUS_NOT_SUBMITTED;
                if (pending == KERNEL_BLOCK_STATUS_NOT_SUBMITTED)
                    error = block_write_aligned(device, offset + total, buffer, accepted, &completed);
                else if (!pending) {
                    completed = accepted;
                    kernel_task_account_write(accepted);
                } else error = block_error(pending);
            } else if (accepted) error = block_error(kernel_block_write_bytes(device, offset + total,
                buffer, accepted, buffer + window, sector, &completed));
            total += completed;
        } else {
            if (direct || (!within && amount % sector == 0)) {
                error = block_error(kernel_block_read_at(device, offset + total, buffer, amount));
                if (!error) completed = amount;
            } else error = block_error(kernel_block_read_bytes(device, offset + total, buffer,
                amount, buffer + window, sector, &completed));
            if (completed) {
                access = kernel_copy_to_user_iov(mm, &cursor, buffer, completed, &copied);
                total += copied;
            }
        }
        if (error) break;
        if (access == KERNEL_UACCESS_STATUS_FAULT) { error = -KERNEL_EFAULT; break; }
        if (access || copied != amount) { status = KERNEL_FILES_STATUS_STATE; break; }
    }
    if (scratch.allocator) kernel_task_io_buffer_release(&scratch);
    else kernel_heap_release(file->heap, buffer);
    if (status) return status;
    if (!positioned) file->offset += total;
    *result = total ? (int64_t)total : error;
    if (writing && total && (flags & KERNEL_FILES_O_DSYNC)) {
        error = kernel_block_file_sync(file);
        if (error) *result = error;
    }
    return KERNEL_FILES_STATUS_OK;
}
int kernel_block_file_pread(struct kernel_open_file_description *file, uint64_t offset,
    void *buffer, size_t size, uint32_t status_flags, size_t *completed)
{
    *completed = 0;
    uint64_t capacity = __atomic_load_n(&file->block->capacity_bytes, __ATOMIC_ACQUIRE);
    if (offset >= capacity) return 0;
    if (size > capacity - offset) size = capacity - offset;
    if (!size) return 0;
    void *scratch = 0;
    size_t sector = kernel_block_logical_size(file->block);
    if (status_flags & KERNEL_FILES_O_DIRECT) {
        if (!sector || offset % sector || size % sector) return -KERNEL_EINVAL;
        int error = block_error(kernel_block_read_at(file->block, offset, buffer, size));
        if (!error) *completed = size;
        return error;
    }
    enum kernel_heap_status allocation = kernel_heap_allocate(file->heap, sector, &scratch);
    if (allocation) return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    int error = block_error(kernel_block_read_bytes(file->block, offset, buffer, size, scratch, sector, completed));
    kernel_heap_release(file->heap, scratch);
    return error;
}
int kernel_block_file_pwrite(struct kernel_open_file_description *file, uint64_t offset,
    const void *buffer, size_t size, uint32_t status_flags, size_t *completed)
{
    *completed = 0;
    if (!kernel_open_file_writable(file)) return -KERNEL_EBADF;
    uint64_t capacity = __atomic_load_n(&file->block->capacity_bytes, __ATOMIC_ACQUIRE);
    if (!size) return 0;
    if (offset >= capacity) return -KERNEL_ENOSPC;
    if (size > capacity - offset) size = capacity - offset;
    void *scratch = 0;
    size_t sector = kernel_block_logical_size(file->block);
    if (status_flags & KERNEL_FILES_O_DIRECT) {
        if (!sector || offset % sector || size % sector) return -KERNEL_EINVAL;
        return block_write_aligned(file->block, offset, buffer, size, completed);
    }
    enum kernel_heap_status allocation = kernel_heap_allocate(file->heap, sector, &scratch);
    if (allocation) return allocation == KERNEL_HEAP_STATUS_EMPTY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    int error = block_error(kernel_block_write_bytes(file->block, offset, buffer, size, scratch, sector, completed));
    kernel_heap_release(file->heap, scratch);
    return error;
}
static int transfer(struct kernel_mm *mm, uint64_t argument, void *data, size_t size, int from_user)
{
    size_t copied = 0;
    enum kernel_uaccess_status status = from_user ?
        kernel_copy_from_user(mm, data, argument, size, &copied) :
        kernel_copy_to_user(mm, argument, data, size, &copied);
    return status || copied != size ? -KERNEL_EFAULT : 0;
}
int64_t kernel_block_file_ioctl(struct kernel_files *files, struct kernel_open_file_description **owner,
    struct kernel_mm *mm, uint64_t command, uint64_t argument)
{
    struct kernel_open_file_description *file = *owner;
    struct kernel_block_device *device = file->block;
    uint64_t value = 0;
    uint32_t integer = 0;
    switch (command) {
    case 0x1260: /* BLKGETSIZE: native unsigned long, in 512-byte sectors. */
        value = __atomic_load_n(&device->capacity_bytes, __ATOMIC_ACQUIRE) / 512;
        return transfer(mm, argument, &value, sizeof(value), 0);
    case 0x80081272: /* BLKGETSIZE64 */
        value = __atomic_load_n(&device->capacity_bytes, __ATOMIC_ACQUIRE);
        return transfer(mm, argument, &value, sizeof(value), 0);
    case 0x1268: integer = kernel_block_logical_size(device); break; /* BLKSSZGET */
    case 0x125e: integer = kernel_block_read_only(device); break; /* BLKROGET */
    case 0x80081270: integer = __atomic_load_n(&device->soft_block_size, __ATOMIC_ACQUIRE); break;
    case 0x125d: /* BLKROSET */
        if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN))return -KERNEL_EACCES;
        if (transfer(mm, argument, &integer, sizeof(integer), 1)) return -KERNEL_EFAULT;
        return kernel_block_set_read_only(device, integer != 0);
    case 0x40081271: { /* BLKBSZSET changes the shared software size. */
        if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN))return -KERNEL_EACCES;
        if(!argument)return -KERNEL_EINVAL;
        if (transfer(mm, argument, &integer, sizeof(integer), 1)) return -KERNEL_EFAULT;
        if (integer < 512 || integer > BOAROS_PAGE_SIZE || (integer & (integer - 1)) ||
            integer < kernel_block_logical_size(device)) return -KERNEL_EINVAL;
        int claim = !(file->open_flags & BLOCK_OPEN_EXCLUSIVE);
        int error = claim ? kernel_block_claim(device, file) : 0;
        if (error) return error;
        error = kernel_block_file_sync(file);
        if (!error) __atomic_store_n(&device->soft_block_size, integer, __ATOMIC_RELEASE);
        if (claim) kernel_block_release_claim(device, file);
        return error;
    }
    case 0x1261: { /* BLKFLSBUF: drain the mounted holder before raw flush. */
        if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN))return -KERNEL_EACCES;
        int error = kernel_vfs_sync_block_device(device);
        return error ? error : kernel_block_file_sync(file);
    }
    case 0x127f: { /* BLKZEROOUT: byte offset and length. */
        if (!kernel_open_file_writable(file)) return -KERNEL_EBADF;
        uint64_t range[2];
        if (transfer(mm, argument, range, sizeof(range), 1)) return -KERNEL_EFAULT;
        return kernel_block_file_fallocate(file, KERNEL_VFS_FALLOC_ZERO_RANGE, range[0], range[1]);
    }
    case 0x1277: case 0x127d: /* DISCARD, SECURE_DISCARD */
        return -KERNEL_EOPNOTSUPP;
    default:
        return device->ioctl ? device->ioctl(device, files, owner, mm, command, argument) : -KERNEL_ENOTTY;
    }
    return transfer(mm, argument, &integer, sizeof(integer), 0);
}
