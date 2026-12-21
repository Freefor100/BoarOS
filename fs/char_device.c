#include <kernel/credentials.h>
#include "char_device_internal.h"

#include <arch/context.h>
#include <kernel/console.h>
#include <kernel/errno.h>
#include <kernel/random.h>
#include <kernel/files.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include "open_file_internal.h"
#include "pty_internal.h"
#include "vfs_internal.h"
#include <kernel/devpts.h>
#include <kernel/uaccess.h>
#include <kernel/tty.h>
#include <kernel/loop.h>
#include <kernel/nvme.h>

#include <string.h>

extern __attribute__((weak)) const struct kernel_char_device *kernel_nvme_char_device_lookup(uint64_t);

static int empty_read(void *instance, struct kernel_task *caller, uint32_t flags, void *buffer, size_t size,
                      size_t *bytes_read)
{
    (void)instance; (void)caller;
    (void)flags;
    (void)buffer;
    (void)size;
    *bytes_read = 0U;
    return 0;
}

static int zero_read(void *instance, struct kernel_task *caller, uint32_t flags, void *buffer, size_t size,
                     size_t *bytes_read)
{
    (void)instance; (void)caller;
    (void)flags;
    memset(buffer, 0, size);
    *bytes_read = size;
    return 0;
}

static int console_read(void *instance, struct kernel_task *caller, uint32_t flags, void *buffer, size_t size,
                        size_t *bytes_read)
{
    (void)instance; (void)caller;
    return kernel_console_read_buffer(flags, buffer, size, bytes_read);
}

static int discard_write(void *instance, struct kernel_task *caller, uint32_t flags, const void *buffer, size_t size,
                         size_t *bytes_written)
{
    (void)instance; (void)caller; (void)flags;
    (void)buffer;
    *bytes_written = size;
    return 0;
}

static int console_write(void *instance, struct kernel_task *caller, uint32_t flags, const void *buffer, size_t size,
                         size_t *bytes_written)
{
    (void)instance; (void)caller; (void)flags;
    const unsigned char *bytes = buffer;
    for (size_t i = 0U; i < size; i++) kernel_console_putc((char)bytes[i]);
    *bytes_written = size;
    return 0;
}

static uint32_t memory_poll(void *instance, uint32_t flags, uint32_t requested,
                            struct kernel_wait_queue **out_queue)
{
    (void)instance; (void)flags;
    (void)requested;
    if (out_queue) *out_queue = 0;
    return KERNEL_POLLIN | KERNEL_POLLOUT | KERNEL_POLLRDNORM |
           KERNEL_POLLWRNORM;
}

static uint32_t console_poll(void *instance, uint32_t flags, uint32_t requested,
                             struct kernel_wait_queue **queue)
{
    (void)instance; (void)flags;
    return kernel_console_poll(requested, queue);
}

static int urandom_read(void *instance, struct kernel_task *caller, uint32_t flags, void *buffer, size_t size,
                        size_t *bytes_read)
{
    (void)instance; (void)caller;
    (void)flags;
    (void)kernel_random_fill(buffer, size);
    *bytes_read = size;
    return 0;
}

static int random_read(void *instance, struct kernel_task *caller, uint32_t flags, void *buffer, size_t size,
                       size_t *bytes_read)
{
    (void)instance; (void)caller;
    int result = kernel_random_wait_ready(flags & KERNEL_FILES_O_NONBLOCK);
    if (result == -KERNEL_EINTR) {
        kernel_signal_note_syscall_restart(kernel_task_current());
        result = -KERNEL_ERESTARTSYS;
    }
    if (result) { *bytes_read = 0; return result; }
    return urandom_read(instance, caller, flags, buffer, size, bytes_read);
}

static int random_write(void *instance, struct kernel_task *caller, uint32_t flags, const void *buffer, size_t size, size_t *bytes_written)
{
    (void)instance; (void)caller; (void)flags;
    kernel_random_mix(buffer, size);
    *bytes_written = size;
    return 0;
}

static uint32_t random_poll(void *instance, uint32_t flags, uint32_t requested,
                            struct kernel_wait_queue **out_queue)
{
    (void)instance; (void)flags;
    (void)requested;
    if (out_queue) *out_queue = kernel_random_wait_queue();
    return kernel_random_ready() ? KERNEL_POLLIN | KERNEL_POLLRDNORM
                                 : KERNEL_POLLOUT | KERNEL_POLLWRNORM;
}

static int random_ioctl(void *instance, struct kernel_task *caller, struct kernel_files *files, struct kernel_open_file_description **owner, struct kernel_mm *mm, uint64_t command, uint64_t argument)
{
    (void)instance; (void)caller; (void)files; (void)owner;
    switch ((unsigned)command) {
    case 0x80045200U: {
        int bits = (int)kernel_random_credited_bits();
        size_t copied = 0;
        return kernel_copy_to_user(mm, argument, &bits, sizeof(bits), &copied) ==
                   KERNEL_UACCESS_STATUS_OK && copied == sizeof(bits)
                   ? 0 : -KERNEL_EFAULT;
    }
    case 0x40085203U: { /* RNDADDENTROPY: native Linux rand_pool_info. */
        int entropy_count, length;
        size_t copied = 0;
        if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_ADMIN))return -KERNEL_EPERM;
        if (kernel_copy_from_user(mm, &entropy_count, argument, sizeof(entropy_count), &copied) !=
                KERNEL_UACCESS_STATUS_OK || copied != sizeof(entropy_count))
            return -KERNEL_EFAULT;
        if (entropy_count < 0) return -KERNEL_EINVAL;
        if (argument > UINT64_MAX - 2 * sizeof(int)) return -KERNEL_EFAULT;
        copied = 0;
        if (kernel_copy_from_user(mm, &length, argument + sizeof(int), sizeof(length), &copied) !=
                KERNEL_UACCESS_STATUS_OK || copied != sizeof(length))
            return -KERNEL_EFAULT;
        if (length < 0 || argument > UINT64_MAX - 2 * sizeof(int) - (unsigned)length)
            return -KERNEL_EFAULT;
        uint8_t input[256];
        uint64_t address = argument + 2 * sizeof(int);
        size_t remaining = (unsigned)length;
        while (remaining) {
            size_t size = remaining < sizeof(input) ? remaining : sizeof(input);
            copied = 0;
            if (kernel_copy_from_user(mm, input, address, size, &copied) !=
                    KERNEL_UACCESS_STATUS_OK || copied != size) {
                kernel_random_erase(input, sizeof(input));
                return -KERNEL_EFAULT;
            }
            kernel_random_mix(input, size);
            address += size;
            remaining -= size;
        }
        kernel_random_erase(input, sizeof(input));
        /* Partial input may be mixed, but a failed request earns no credit. */
        kernel_random_credit_bits((unsigned)entropy_count);
        return 0;
    }
    case 0x40045201U: /* RNDADDTOENTCNT */
    case 0x5204U: /* RNDZAPENTCNT */
    case 0x5206U: /* RNDCLEARPOOL */
    case 0x5207U: /* RNDRESEEDCRNG */
        return -KERNEL_ENOTSUP;
    default:
        return -KERNEL_EINVAL;
    }
}

static int full_write(void *instance, struct kernel_task *caller, uint32_t flags,
                      const void *buffer, size_t size, size_t *written)
{
    (void)instance; (void)caller; (void)flags; (void)buffer; (void)size;
    *written = 0;
    return -KERNEL_ENOSPC;
}

static const struct kernel_char_device devices[] = {
    {.rdev=MEMORY_DEV_NULL, .kind=KERNEL_OPEN_FILE_KIND_NULL, .discard_writes=1,
     .splice_write=1, .positioned=1, .empty_range_fault=1,
     .stateless_io=1,
     .read=empty_read, .write=discard_write, .poll=memory_poll},
    {.rdev=MEMORY_DEV_ZERO, .kind=KERNEL_OPEN_FILE_KIND_ZERO, .discard_writes=1,
     .splice_read=1, .splice_write=1, .positioned=1, .empty_range_fault=1,
     .stateless_io=1, .zero_fill=1,
     .read=zero_read, .write=discard_write, .poll=memory_poll},
    {.rdev=MEMORY_DEV_FULL, .kind=KERNEL_OPEN_FILE_KIND_FULL, .discard_writes=1,
     .splice_read=1, .positioned=1, .empty_range_fault=1,
     .stateless_io=1, .zero_fill=1,
     .read=zero_read, .write=full_write, .poll=memory_poll},
    {.rdev=0x501, .kind=KERNEL_OPEN_FILE_KIND_CONSOLE, .read_once=1,
     .read=console_read, .write=console_write, .poll=console_poll},
    {.rdev=0x108, .kind=KERNEL_OPEN_FILE_KIND_RANDOM, .positioned=1,
     .splice_read=1, .splice_write=1, .empty_range_fault=1, .ioctl=random_ioctl,
     .interruptible_bulk=1, .read=random_read, .write=random_write, .poll=random_poll},
    {.rdev=0x109, .kind=KERNEL_OPEN_FILE_KIND_URANDOM, .positioned=1,
     .splice_read=1, .splice_write=1, .empty_range_fault=1, .ioctl=random_ioctl,
     .interruptible_bulk=1, .read=urandom_read, .write=random_write, .poll=memory_poll},
};

const struct kernel_char_device *kernel_char_device_lookup(uint64_t rdev)
{
    const struct kernel_char_device *tty = kernel_tty_device_lookup(rdev);
    if (tty) return tty;
    if (rdev == 0x502 || (rdev >= 0x8800 && rdev < 0x8840)) return kernel_tty_device_template();
    if (rdev == kernel_rtc_device.rdev) return &kernel_rtc_device;
    if (rdev == kernel_loop_control_device.rdev) return &kernel_loop_control_device;
    for (size_t i = 0U; i < sizeof(devices) / sizeof(devices[0]); i++)
        if (devices[i].rdev == rdev) return &devices[i];
    if (((rdev >> 8) & 0xfff) == 240 && kernel_nvme_char_device_lookup)
        return kernel_nvme_char_device_lookup(rdev);
    return 0;
}

int kernel_char_device_open(struct kernel_open_file_description *file,
                            uint32_t flags)
{
    if (!file || !file->device || file->device_opened) return -KERNEL_EINVAL;
    int error;
    if (kernel_devpts_file_mount(&file->file)) {
        error = kernel_pty_open(&file->file, file->heap, kernel_task_current(), flags,
            &file->device_instance, &file->device);
    } else {
        struct kernel_vfs_stat stat;
        int pty_category = file->device == kernel_tty_device_template();
        /* 动态 slave 必须有 devpts 绑定；同设备号的普通节点没有实例 owner。 */
        error = pty_category ? (file->file.private_data ?
            kernel_vfs_fstat(&file->file, &stat) : -KERNEL_EIO) : 0;
        if (!error && pty_category && file->file.private_data && stat.rdev == 0x502) {
            struct kernel_vfs_path *parent=NULL,*pts=NULL;
            error=kernel_vfs_path_parent_pin(file->file.path,&parent);
            if (!error) error=parent ? kernel_vfs_path_lookup(parent,"pts",3,&pts) : -KERNEL_ENODEV;
            if (!error) error = kernel_pty_open_ptmx(kernel_vfs_path_mount(pts), file->heap,
                kernel_task_current(), flags, &file->device_instance, &file->device);
            if (pts && kernel_vfs_path_release(&pts)) __builtin_trap();
            if (parent && kernel_vfs_path_release(&parent)) __builtin_trap();
        } else if (!error && pty_category) error = -KERNEL_EIO;
        else if (!error) error = file->device->open ? file->device->open(file->heap,
        kernel_task_current(), flags, &file->file, &file->device_instance) : 0;
    }
    if (!error) file->device_opened = 1;
    return error;
}
