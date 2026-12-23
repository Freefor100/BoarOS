#include <kernel/swap.h>
#include <arch/context.h>
#include <arch/aarch64/psci.h>
#include <arch/aarch64/smp.h>
#include <arch/elf.h>
#include <arch/mmu.h>
#include <arch/platform_io.h>
#include <arch/task.h>
#include <arch/timer.h>
#include <kernel/bpf.h>
#include <kernel/dtb.h>
#include <kernel/elf_image.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/hugetlb.h>
#include <kernel/igb.h>
#include <kernel/io_uring.h>
#include <kernel/ipc_namespace.h>
#include <kernel/keys.h>
#include <kernel/log.h>
#include <kernel/loop.h>
#include <kernel/mqueue.h>
#include <kernel/msg.h>
#include <kernel/network.h>
#include <kernel/nvme.h>
#include <kernel/open_file.h>
#include <kernel/process_acct.h>
#include <kernel/random.h>
#include <kernel/reboot.h>
#include <kernel/rtc.h>
#include <kernel/scheduler.h>
#include <kernel/sem.h>
#include <kernel/shm.h>
#include <kernel/socket.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/vfs.h>
#include <kernel/virtio_pci_block.h>
#include <kernel/virtio_pci_net.h>
#include <kernel/virtio_pci_rng.h>
#include <platform/aarch64_its.h>
#include <platform/aarch64_pci.h>
#include <platform/aarch64_smmuv3.h>
#include <platform/aarch64_virt.h>
#include <platform/aarch64_virtio.h>
#include "../fs/cgroup_internal.h"
#include "init-config.h"

extern unsigned char __boot_stack_bottom[], __boot_stack_top[];
#ifdef BOAROS_AARCH64_SMP_TEST
int aarch64_test_smp(struct physical_page_allocator *, uint32_t frequency);
#endif

enum { ROOT_PCI_DISKS = 8, VIRTIO_NET = 1, VIRTIO_BLOCK = 2, VIRTIO_RNG = 4 };

static struct {
    struct kernel_heap heap;
    struct virtio_block_device device;
    struct virtio_pci_block pci_disks[ROOT_PCI_DISKS];
    struct kernel_block_device partitions[1 + ROOT_PCI_DISKS][KERNEL_BLOCK_GPT_PARTITIONS];
    struct virtio_pci_net net;
    struct virtio_pci_rng rng;
    struct kernel_network *network;
    struct kernel_igb_rx *igb;
    struct kernel_vfs_mount *mount;
    struct kernel_open_file_description *executable_file, *interpreter_file;
    struct kernel_elf64_source *executable, *interpreter;
    struct kernel_exec_image image;
    struct kernel_files files;
    struct kernel_fs_context fs;
    uint32_t frequency, block_irq;
    unsigned entry_level, mmio_disk, pci_disks_started;
} root;

static int heap_physical(const void *pointer, uint64_t *physical)
{
    return arch_direct_map_va_to_pa((uintptr_t)pointer, 1, physical) == ARCH_DIRECT_MAP_STATUS_OK;
}

static int block_dma(const void *pointer, uint64_t size, uint64_t *physical)
{
    return arch_direct_map_va_to_pa((uintptr_t)pointer, size, physical) == ARCH_DIRECT_MAP_STATUS_OK;
}

static void log_status(const char *message, uint64_t status)
{
    static const char digits[] = "0123456789abcdef";
    char encoded[19] = "0x0000000000000000";
    for (unsigned i = 0; i < 16; ++i) encoded[17 - i] = digits[(status >> (4 * i)) & 15];
    aarch64_virt_puts(message);
    aarch64_virt_puts(encoded);
    aarch64_virt_puts("\n");
}

static _Noreturn void finish_machine(enum kernel_reboot_action action)
{
    (void)arch_interrupt_save();
    if (action != KERNEL_REBOOT_HALT) {
        uint32_t function = action == KERNEL_REBOOT_RESTART ? AARCH64_PSCI_SYSTEM_RESET : AARCH64_PSCI_SYSTEM_OFF;
        int64_t result = aarch64_psci_call(root.entry_level, function, 0, 0, 0);
        log_status("AArch64 firmware shutdown returned ", (uint64_t)result);
    }
    for (;;) arch_cpu_wait();
}

static int prepare_init(void)
{
    int error = 0;
    if (kernel_fs_context_create(&root.fs, root.mount, &root.heap)) return -KERNEL_ENOMEM;
    KERNEL_FS_PATHS(paths, &root.fs);
    enum kernel_open_file_status file = kernel_open_file_create_executable(&root.heap,
        root.mount, init_path, &root.executable_file, &error);
    if (file) return file == KERNEL_OPEN_FILE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    if (error) return error;
    enum kernel_elf64_source_status source = kernel_elf64_source_create(&root.heap,
        &root.executable_file, BOAROS_PAGE_SIZE, ARCH_ELF_MACHINE, &root.executable);
    if (source) return source == KERNEL_ELF64_SOURCE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
        source == KERNEL_ELF64_SOURCE_STATUS_IO ? -KERNEL_EIO : -KERNEL_ENOEXEC;
    const char *interpreter = kernel_elf64_source_interpreter(root.executable, NULL);
    if (interpreter) {
        const struct kernel_vfs_open_request open = {
            .flags = KERNEL_VFS_OPEN_FOLLOW | KERNEL_VFS_OPEN_EXECUTABLE,
        };
        file = kernel_open_file_create_at(&root.heap, paths.cwd, paths.root, interpreter, &open,
            &root.interpreter_file, NULL, &error);
        if (file) return file == KERNEL_OPEN_FILE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        if (error) return error;
        source = kernel_elf64_source_create_interpreter(&root.heap, &root.interpreter_file,
            BOAROS_PAGE_SIZE, ARCH_ELF_MACHINE, &root.interpreter);
        if (source) return source == KERNEL_ELF64_SOURCE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
            source == KERNEL_ELF64_SOURCE_STATUS_IO ? -KERNEL_EIO : -KERNEL_ELIBBAD;
        if (kernel_elf64_source_interpreter(root.interpreter, NULL)) return -KERNEL_ELIBBAD;
    }
    const struct kernel_exec_image_request request = {
        .executable_source = root.executable, .interpreter_source = root.interpreter,
        .executable = {init_path, sizeof(init_path) - 1},
        .arguments = init_arguments, .argument_count = INIT_ARGUMENTS_COUNT,
        .environment = init_environment, .environment_count = INIT_ENVIRONMENT_COUNT,
    };
    int64_t result = 0;
    if (kernel_exec_image_prepare(&request, &root.heap, &root.image, &result))
        return result ? (int)result : -KERNEL_EIO;
    /* The image holds its own references before PID 1 becomes runnable. */
    if ((root.interpreter && kernel_elf64_source_release(&root.interpreter)) ||
        kernel_elf64_source_release(&root.executable)) return -KERNEL_EIO;
    if (kernel_files_create(&root.files, &root.heap)) return -KERNEL_ENOMEM;
    for (unsigned i = 0; i < 3; ++i) {
        if (kernel_files_open_boot_console(&root.files, paths.root, i, &result)) return -KERNEL_EIO;
        if (result) return (int)result;
    }
    enum kernel_scheduler_status created = kernel_user_thread_create(&root.image.mm,
        &root.files, &root.fs, root.image.entry, root.image.stack_pointer, root.image.thread_pointer);
    if (created) return created == KERNEL_SCHEDULER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    return 0;
}

static int unregister_disk(struct kernel_block_device *disk, unsigned index)
{
    for (unsigned part = 0; part < KERNEL_BLOCK_GPT_PARTITIONS; ++part) {
        struct kernel_block_device *device = &root.partitions[index][part];
        if (device->registered && kernel_block_unregister(device)) return -KERNEL_EBUSY;
    }
    return disk->registered && kernel_block_unregister(disk) ? -KERNEL_EBUSY : 0;
}

static int release_root(void)
{
    if ((root.files.state == KERNEL_FILES_LIVE || root.files.state == KERNEL_FILES_CLEANUP) &&
        kernel_files_release(&root.files)) return -KERNEL_EIO;
    if ((root.fs.state == KERNEL_FS_CONTEXT_LIVE || root.fs.state == KERNEL_FS_CONTEXT_CLEANUP) &&
        kernel_fs_context_release(&root.fs)) return -KERNEL_EIO;
    if (kernel_exec_image_cleanup(&root.heap, &root.image) ||
        (root.interpreter && kernel_elf64_source_release(&root.interpreter)) ||
        (root.executable && kernel_elf64_source_release(&root.executable)) ||
        (root.interpreter_file && kernel_open_file_release(&root.interpreter_file)) ||
        (root.executable_file && kernel_open_file_release(&root.executable_file))) return -KERNEL_EIO;
    /* Drain user output before shutdown diagnostics use the raw UART. */
    int error = aarch64_virt_tty_drain();
    if (error) return error;
    error = kernel_network_stop(&root.network);
    if (error) return error;
    if (root.igb) {
        error = kernel_igb_rx_stop(root.igb);
        if (!error) error = kernel_igb_rx_destroy(root.igb);
        if (error) return error;
        root.igb = NULL;
    }
    if (root.net.device.transport.context || root.net.pci.function.host) {
        error = virtio_pci_net_stop(&root.net);
        if (error) return error;
        log_status("AArch64 VirtIO net interrupts=", root.net.device.statistics.interrupts);
    }
    if (root.rng.device.transport.context || root.rng.pci.function.host) {
        error = virtio_pci_rng_stop(&root.rng);
        if (error) return error;
        log_status("AArch64 VirtIO RNG bytes=", root.rng.device.bytes);
        log_status("AArch64 VirtIO RNG errors=", root.rng.device.errors);
        log_status("AArch64 VirtIO RNG timeouts=", root.rng.device.timeouts);
    }
    kernel_process_acct_shutdown();
    error = kernel_swap_shutdown();
    if (!error) error = kernel_vfs_disk_cleanup_pending();
    if (error) return error;
    if (root.mount) {
        error = kernel_loop_shutdown_mounts(root.mount);
        if (!error) error = kernel_vfs_unmount(root.mount);
        if (error) return error;
        root.mount = NULL;
    }
    physical_page_drain_base_spares(root.heap.page_allocator);
    error = kernel_nvme_bus_stop();
    if (error) return error;
    while (root.pci_disks_started) {
        unsigned slot = root.pci_disks_started - 1;
        struct virtio_pci_block *pci = &root.pci_disks[slot];
        error = unregister_disk(&pci->device.block, root.mmio_disk + slot);
        if (error) return error;
        if (virtio_pci_block_destroy(pci)) return -KERNEL_EIO;
        root.pci_disks_started--;
    }
    if (root.mmio_disk && unregister_disk(&root.device.block, 0)) return -KERNEL_EBUSY;
    if (root.device.state && virtio_block_destroy(&root.device)) return -KERNEL_EIO;
    struct pci_host *host = aarch64_virt_pci_host();
    if ((host && pci_host_claimed(host)) || !aarch64_virt_pci_irqs_idle()) return -KERNEL_EBUSY;
    if (!aarch64_smmuv3_stop() || !aarch64_its_stop()) return -KERNEL_EBUSY;
    for (unsigned cpu = 0; cpu < kernel_cpu_get_boot_count(); ++cpu) {
        uint64_t count = aarch64_its_interrupts(cpu);
        if (count) {
            char label[] = "AArch64 ITS CPU 0 interrupts=";
            label[sizeof("AArch64 ITS CPU ") - 1] = '0' + cpu;
            log_status(label, count);
        }
    }
    error = aarch64_virt_tty_stop();
    if (error) return error;
    if (kernel_mqueue_shutdown() || kernel_ipc_initial_shutdown() || kernel_bpf_shutdown(&root.heap) ||
        kernel_cgroup_shutdown(&root.heap) || kernel_keys_shutdown(&root.heap) ||
        kernel_hstate_shutdown(root.heap.page_allocator)) return -KERNEL_EBUSY;
    kernel_rtc_shutdown();
    log_status("AArch64 PCI interrupts=", aarch64_virt_pci_interrupts());
    log_status("AArch64 PL031 alarm interrupts=", aarch64_virt_rtc_stop());
    return 0;
}

static void wait_cleanup(int retry)
{
    uintptr_t irq = arch_interrupt_save();
    uint64_t deadline = retry ? arch_time_read() + root.frequency / 100 : 0;
    kernel_scheduler_wait_cleanup(deadline);
    arch_interrupt_restore(irq);
}

static int start_devices(const struct dtb_boot_info *info)
{
    struct physical_page_allocator *allocator = root.heap.page_allocator;
    struct pci_host *host = aarch64_virt_pci_host();
    int error = aarch64_virtio_start_rng(&root.rng.device, info, allocator, root.frequency);
    if (error) return error;
    int bdf = root.rng.device.transport.context ? -1 : aarch64_virt_pci_find_virtio(VIRTIO_RNG, 0);
    if (bdf >= 0) {
        error = virtio_pci_rng_start(&root.rng, host, bdf, allocator, root.frequency);
        if (error) return error;
    }
    error = aarch64_virtio_init_net(&root.net.device, info, allocator, root.frequency);
    if (error) return error;
    bdf = root.net.device.configured ? -1 : aarch64_virt_pci_find_virtio(VIRTIO_NET, 0);
    if (bdf >= 0) {
        error = virtio_pci_net_start(&root.net, host, bdf, allocator, root.frequency);
        if (error) return error;
    }
    if (host && !root.net.device.configured) {
        error = kernel_igb_open_optional(&root.igb, host, &root.heap, allocator, root.frequency);
        if (error) return error;
    }
    error = root.igb ? kernel_network_igb_start(&root.network, &root.heap, root.igb, root.frequency) :
        kernel_network_start(&root.network, &root.heap, root.net.device.configured ? &root.net.device : NULL,
                             root.frequency);
    if (!error && host)
        error = kernel_nvme_bus_start(host, &root.heap, allocator, root.frequency, info->nvme_multiqueue);
#if BOAROS_USER_SMP
    if (!error) error = kernel_socket_start_tcp_owners();
#endif
    return error;
}

static int register_disk(struct virtio_block_device *disk, unsigned index, uint32_t irq)
{
    if (kernel_block_register(&disk->block, KERNEL_BLOCK_DEVICE_NUMBER(index)) ||
        !virtio_block_enable_irq(disk, irq)) return -KERNEL_EIO;
    return kernel_block_scan_partitions(&disk->block, root.partitions[index]);
}

static int start_disks(void)
{
    if (root.mmio_disk) {
        int error = register_disk(&root.device, 0, root.block_irq);
        if (error) return error;
    }
    struct pci_host *host = aarch64_virt_pci_host();
    for (int bdf = aarch64_virt_pci_find_virtio(VIRTIO_BLOCK, 0); bdf >= 0;
         bdf = aarch64_virt_pci_find_virtio(VIRTIO_BLOCK, (unsigned)bdf + 1)) {
        unsigned slot = root.pci_disks_started;
        if (slot == ROOT_PCI_DISKS) return -KERNEL_ENOSPC;
        struct virtio_pci_block *disk = &root.pci_disks[slot];
        enum virtio_block_status status = virtio_pci_block_init(disk, host, bdf,
            root.heap.page_allocator, block_dma, root.frequency);
        if (disk->pci.function.host) root.pci_disks_started++;
        if (status) return status == VIRTIO_BLOCK_DRIVER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        int error = register_disk(&disk->device, root.mmio_disk + slot, disk->pci.irq);
        if (error) return error;
    }
    return 0;
}

static void root_service(void *boot_info)
{
    uintptr_t irq = arch_interrupt_save();
    kernel_scheduler_register_cleanup();
    arch_interrupt_restore(irq);
    kernel_reboot_enable();
    kernel_rtc_attach();

#ifdef BOAROS_AARCH64_SMP_TEST
    int test_result = aarch64_test_smp(root.heap.page_allocator, root.frequency);
    if (test_result) {
        log_status("AArch64 SMP worker test failed, status=", test_result);
        finish_machine(KERNEL_REBOOT_HALT);
    }
    aarch64_virt_puts("AArch64 SMP remote workers, wakeups and translation replacement passed\n");
#endif

    int error = start_disks();
    struct kernel_block_device *disk = root.mmio_disk ? &root.device.block : &root.pci_disks[0].device.block;
    if (!error) error = kernel_vfs_disk_create(&root.heap, KERNEL_BLOCK_DEVICE_NUMBER(0),
        kernel_block_read_only(disk), "/dev/block/252:0", "ext4", NULL, &root.mount);
    if (!error) {
        /* Publish the mount before PID 1 can read the kernel message ring. */
        for (const char *character = "BoarOS: AArch64 ext4 root mounted\n"; *character; ++character)
            (void)kernel_log_putc(6, *character);
        error = aarch64_virt_tty_start(&root.heap, root.frequency);
    }
    if (!error) error = start_devices(boot_info);
    if (!error) error = prepare_init();
    if (error) log_status("AArch64 root boot failed, errno=", (uint64_t)(int64_t)error);
    else aarch64_virt_puts("AArch64 ext4 root mounted and PID 1 started\n");
    int stopping = error != 0;
    enum kernel_reboot_action action = KERNEL_REBOOT_NONE;
    unsigned attempts = 0;
    struct kernel_thread_completion init = {0};
    for (;;) {
        struct kernel_thread_completion completion;
        enum kernel_scheduler_status status;
        irq = arch_interrupt_save();
        do {
            status = kernel_scheduler_reap_one(&completion);
            if (status == KERNEL_SCHEDULER_STATUS_OK && completion.kind == KERNEL_THREAD_KIND_USER &&
                completion.tid == 1) {
                init = completion;
                stopping = 1;
            }
        } while (status == KERNEL_SCHEDULER_STATUS_OK ||
                 (status == KERNEL_SCHEDULER_STATUS_EMPTY && kernel_scheduler_reap_pending()));
        action = kernel_reboot_action_requested();
        stopping |= action != KERNEL_REBOOT_NONE;
        int pending = stopping && kernel_scheduler_stop_users();
        arch_interrupt_restore(irq);
        int deferred = kernel_io_uring_mm_cleanup_pending() ? kernel_io_uring_mm_cleanup() : 0;
        if (stopping && !pending && !deferred) {
            int cleanup = release_root();
            if (!cleanup) {
                if (init.tid) {
                    log_status("AArch64 PID 1 exited, reason=", init.reason);
                    log_status("AArch64 PID 1 exit status=", init.status);
                }
#if BOAROS_MAX_CPUS > 1
                int stopped = aarch64_smp_stop();
                if (stopped) {
                    log_status("AArch64 SMP stop failed, status=", stopped);
                    finish_machine(KERNEL_REBOOT_HALT);
                }
#if BOAROS_USER_SMP
                for (unsigned i = 0; i < kernel_cpu_get_boot_count(); ++i) {
                    const struct kernel_cpu *cpu = aarch64_smp_cpu(i);
                    char label[] = "AArch64 user CPU 0\n";
                    label[sizeof(label) - 3] = '0' + i;
                    aarch64_virt_puts(label);
                    log_status("  traps=", cpu->user_traps);
                    log_status("  returns=", cpu->user_returns);
                    log_status("  local IRQs=", cpu->user_local_interrupts);
                    log_status("  syscalls=", cpu->syscall_dispatches);
                    log_status("  instruction requests=", cpu->rfence_requests);
                }
#endif
#endif
                aarch64_virt_puts("AArch64 root and device owners released\n");
                if (action == KERNEL_REBOOT_POWER_OFF)
                    aarch64_virt_puts("AArch64 reboot action=poweroff\n");
                finish_machine(action);
            }
            log_status("AArch64 root cleanup failed, errno=", (uint64_t)(int64_t)cleanup);
            if (++attempts == 3) finish_machine(KERNEL_REBOOT_HALT);
            wait_cleanup(1);
            continue;
        }
        if (status != KERNEL_SCHEDULER_STATUS_EMPTY && status != KERNEL_SCHEDULER_STATUS_BUSY &&
            status != KERNEL_SCHEDULER_STATUS_RESOURCE_CLEANUP) {
            log_status("AArch64 root reaper failed, status=", status);
            finish_machine(KERNEL_REBOOT_HALT);
        }
        wait_cleanup(status == KERNEL_SCHEDULER_STATUS_RESOURCE_CLEANUP || deferred);
    }
}

int aarch64_virt_root_boot(const struct dtb_boot_info *info, struct physical_page_allocator *allocator,
                          uint32_t frequency, unsigned entry_level)
{
    uint64_t realtime;
    int rtc = arch_rtc_read_ns(&realtime);
    if (kernel_time_init(frequency, rtc ? NULL : &realtime) ||
        kernel_scheduler_init(allocator, (uintptr_t)__boot_stack_bottom, (uintptr_t)__boot_stack_top)) return 1;
#if BOAROS_MAX_CPUS > 1
    int smp = aarch64_smp_start(frequency, entry_level);
    if (smp) return 0x100 + smp;
#endif
    if (!aarch64_virt_pci_init(info, allocator, frequency)) return 0x200;
    root.entry_level = entry_level;
#if BOAROS_AARCH64_SMMUV3_TEST
    extern int aarch64_test_smmuv3(struct pci_host *, struct physical_page_allocator *, uint32_t);
    int test = aarch64_test_smmuv3(aarch64_virt_pci_host(), allocator, frequency);
    if (test) { log_status("AArch64 SMMUv3 test failure ", test); return 0x202; }
    if (!aarch64_smmuv3_stop() || !aarch64_its_stop()) return 0x201;
    aarch64_virt_puts("AArch64 SMMUv3 isolation and reclamation passed\n");
    finish_machine(KERNEL_REBOOT_POWER_OFF);
#endif
    enum virtio_block_status disk = aarch64_virtio_find_block(&root.device, info, allocator,
        frequency, &root.block_irq);
    if (disk == VIRTIO_BLOCK_DRIVER_STATUS_NOT_BLOCK) {
        if (aarch64_virt_pci_find_virtio(VIRTIO_BLOCK, 0) < 0) {
            if (!aarch64_smmuv3_stop()) return 0x201;
            aarch64_virt_puts("AArch64 no VirtIO root disk attached\n");
            return 0;
        }
    } else {
        if (disk) return 0x10 + disk;
        root.mmio_disk = 1;
    }
    root.frequency = frequency;
    if ((!kernel_random_available() && kernel_random_initialize(info->rng_seed, info->rng_seed_size)) ||
        kernel_heap_init(&root.heap, allocator, heap_physical) ||
        kernel_exec_image_bind(allocator, aarch64_kernel_page_table()) ||
        kernel_shm_init(&root.heap, allocator) || kernel_sem_init(&root.heap) ||
        kernel_msg_init(&root.heap) || kernel_mqueue_init(&root.heap)) return 2;
    if (aarch64_timer_start(frequency, KERNEL_TICKS_PER_SECOND) ||
        kernel_thread_create(root_service, (void *)info)) return 3;
    arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    return 0;
}
