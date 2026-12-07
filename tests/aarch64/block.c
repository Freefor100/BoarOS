#include <arch/context.h>
#include <arch/elf.h>
#include <arch/mmu.h>
#include <arch/timer.h>
#include <kernel/dtb.h>
#include <kernel/elf_image.h>
#include <kernel/files.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/open_file.h>
#include <kernel/page_cache.h>
#include <kernel/random.h>
#include <kernel/scheduler.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/vfs.h>
#include <platform/aarch64_virtio.h>
#include <string.h>

static struct virtio_block_device device;
static struct kernel_vfs_mount mount;
extern unsigned char __boot_stack_bottom[], __boot_stack_top[];

struct block_check {
    struct physical_page_allocator *allocator;
    const struct dtb_boot_info *boot;
    uint32_t frequency;
    struct kernel_heap heap;
    struct kernel_page_cache cache;
    int device_ready, registered, cache_ready, mounted, user_started;
    int status;
};

static int heap_physical(const void *pointer, uint64_t *physical)
{
    *physical = aarch64_direct_physical(pointer);
    return 1;
}

static int check_sector(struct kernel_block_device *block)
{
    unsigned char expected[512], data[512];
    if (kernel_block_logical_size(block) != sizeof(data) || block->capacity_bytes < sizeof(data))
        return 0;
    /* The fixture appends unused space after the ext4 filesystem. */
    uint64_t offset = block->capacity_bytes - sizeof(data);
    for (unsigned i = 0; i < sizeof(expected); ++i) expected[i] = (unsigned char)(i ^ 0x57);
    return kernel_block_write_at(block, offset, expected, sizeof(expected)) == KERNEL_BLOCK_STATUS_OK &&
        kernel_block_flush(block) == KERNEL_BLOCK_STATUS_OK &&
        kernel_block_read_at(block, offset, data, sizeof(data)) == KERNEL_BLOCK_STATUS_OK &&
        !memcmp(data, expected, sizeof(data));
}

static int check_mount(struct block_check *check)
{
    static const char expected[] = "BoarOS AArch64 ext4 probe\n";
    if (kernel_heap_init(&check->heap, check->allocator, heap_physical) ||
        kernel_page_cache_init(&check->cache, &check->heap, check->allocator)) return 1;
    check->cache_ready = 1;
    if (kernel_vfs_mount_root(&mount, &device.block, &check->heap, &check->cache)) return 2;
    check->mounted = 1;
    struct kernel_vfs_file file = {0};
    if (kernel_vfs_open(&mount, "/identity", &file)) return 3;
    char data[sizeof(expected)];
    size_t copied;
    int status = 0;
    if (kernel_vfs_pread(&file, 0, data, sizeof(data), &copied, NULL) ||
        copied != sizeof(expected) - 1 || memcmp(data, expected, copied)) status = 4;
    if (kernel_vfs_close(&file) && !status) status = 5;
    return status;
}

static int start_disk_program(struct block_check *check)
{
    static const struct kernel_exec_string init = {"/init", 5};
    struct kernel_open_file_description *file = NULL;
    struct kernel_elf64_source *source = NULL;
    struct kernel_exec_image image = {0};
    struct kernel_files files = {0};
    struct kernel_fs_context fs = {0};
    int path_result;
    int status;
    if (kernel_open_file_create_executable(&check->heap, &mount, init.bytes, &file, &path_result) ||
        path_result) {
        status = 1;
        goto release;
    }
    enum kernel_elf64_source_status source_status = kernel_elf64_source_create(&check->heap, &file,
        BOAROS_PAGE_SIZE, ARCH_ELF_MACHINE, &source);
    if (source_status) {
        status = 0x10 + source_status;
        goto release;
    }
    const struct kernel_exec_image_request request = {
        .executable_source = source, .executable = init, .arguments = &init, .argument_count = 1,
    };
    enum kernel_elf_image_status image_status = kernel_elf_image_build(&request, &check->heap,
        check->allocator, aarch64_kernel_page_table(), &image);
    if (image_status) {
        status = 0x20 + image_status;
        goto release;
    }
    if (kernel_files_create(&files, &check->heap) || kernel_fs_context_create(&fs, &mount, &check->heap)) {
        status = 2;
        goto release;
    }
    enum kernel_scheduler_status task_status = kernel_user_thread_create(&image.mm, &files,
        &fs, image.entry, image.stack_pointer, image.thread_pointer);
    status = task_status ? 0x30 + task_status : 0;
    if (!task_status) check->user_started = 1;

release:
    if (files.state == KERNEL_FILES_LIVE && kernel_files_release(&files)) return 3;
    if (fs.state == KERNEL_FS_CONTEXT_LIVE && kernel_fs_context_release(&fs)) return 4;
    if (kernel_exec_image_cleanup(&check->heap, &image)) return 5;
    if (source && kernel_elf64_source_release(&source)) return 6;
    if (file && kernel_open_file_release(&file)) return 7;
    return status;
}

static void block_worker(void *argument)
{
    struct block_check *check = argument;
    uint32_t irq;
    enum virtio_block_status found = aarch64_virtio_find_block(&device, check->boot,
        check->allocator, check->frequency, &irq);
    if (found) {
        check->status = 0x10 + found;
        return;
    }
    check->device_ready = 1;
    check->registered = kernel_block_register(&device.block, KERNEL_BLOCK_DEVICE_NUMBER(0)) == 0;
    if (!check->registered || !virtio_block_enable_irq(&device, irq)) check->status = 2;
    else if (!check_sector(&device.block)) check->status = 3;
    else {
        int mount_status = check_mount(check);
        if (mount_status) check->status = 0x20 + mount_status;
        else {
            struct virtio_block_statistics statistics;
            virtio_block_get_statistics(&device, &statistics);
            if (!statistics.interrupts || !statistics.sleeps || !statistics.wakes ||
                !statistics.flush_requests || statistics.timeouts || statistics.io_errors)
                check->status = 4;
            else {
                int init_status = start_disk_program(check);
                if (init_status) check->status = 0x100 + init_status;
            }
        }
    }
}

static void release_block_worker(void *argument)
{
    struct block_check *check = argument;
    int status = 0;
    if (check->mounted && kernel_vfs_unmount(&mount)) status = 0x201;
    else if (check->cache_ready && kernel_page_cache_destroy(&check->cache)) status = 0x202;
    else if (check->registered && kernel_block_unregister(&device.block)) status = 0x203;
    else if (check->device_ready && virtio_block_destroy(&device)) status = 0x204;
    if (!check->status) check->status = status;
}

static enum kernel_scheduler_status reap_completion(struct kernel_thread_completion *completion)
{
    for (;;) {
        enum kernel_scheduler_status status = kernel_scheduler_yield_current();
        if (status) return status;
        status = kernel_scheduler_reap_one(completion);
        if (status != KERNEL_SCHEDULER_STATUS_EMPTY) return status;
        arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
        arch_cpu_wait();
        (void)arch_interrupt_save();
    }
}

int aarch64_test_block(struct physical_page_allocator *allocator, const struct dtb_boot_info *boot,
                        uint32_t frequency)
{
    struct block_check check = {.allocator = allocator, .boot = boot, .frequency = frequency};
    if (kernel_time_init(frequency, NULL) != KERNEL_TIME_STATUS_OK ||
        kernel_scheduler_init(allocator, (uintptr_t)__boot_stack_bottom, (uintptr_t)__boot_stack_top) ||
        aarch64_timer_start(frequency, KERNEL_TICKS_PER_SECOND) ||
        kernel_random_initialize(boot->rng_seed, boot->rng_seed_size)) return 1;
    if (kernel_thread_create(block_worker, &check)) return 1;
    int worker_reaped = 0, user_reaped = 0, user_status = 0;
    while (!worker_reaped || (check.user_started && !user_reaped)) {
        struct kernel_thread_completion completion;
        enum kernel_scheduler_status status = reap_completion(&completion);
        if (status) return 0x40 + status;
        if (completion.kind == KERNEL_THREAD_KIND_KERNEL) {
            if (completion.reason != KERNEL_THREAD_EXIT_RETURNED || worker_reaped) return 3;
            worker_reaped = 1;
        } else {
            if (user_reaped) return 4;
            user_reaped = 1;
            if (completion.reason != KERNEL_THREAD_EXIT_SYSCALL || completion.status)
                user_status = 0x300 + completion.reason * 0x10 + completion.status;
        }
    }
    if (kernel_thread_create(release_block_worker, &check)) return 5;
    struct kernel_thread_completion completion;
    if (reap_completion(&completion) || completion.kind != KERNEL_THREAD_KIND_KERNEL ||
        completion.reason != KERNEL_THREAD_EXIT_RETURNED) return 6;
    return check.status ? check.status : user_status;
}
