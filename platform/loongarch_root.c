#include <kernel/virtio_block.h>
#include <kernel/swap.h>
#include "../fs/cgroup_internal.h"
#include <kernel/hugetlb.h>
#include <kernel/bpf.h>
#include <kernel/keys.h>
#include <kernel/process_acct.h>
#include <kernel/reboot.h>
#include <kernel/console.h>
#include <arch/loongarch/smp.h>
#include "init-config.h"
#include <platform/loongarch_virt.h>
#include <platform/loongarch_pci.h>
#include <arch/task.h>
#include <arch/timer.h>
#include <arch/elf.h>
#include <kernel/elf_image.h>
#include <kernel/heap.h>
#include <kernel/page_cache.h>
#include <kernel/vfs.h>
#include <kernel/procfs.h>
#include <kernel/loop.h>
#include <kernel/files.h>
#include <kernel/fs_context.h>
#include <kernel/open_file.h>
#include <kernel/shm.h>
#include <kernel/ipc_namespace.h>
#include <kernel/sem.h>
#include <kernel/msg.h>
#include <kernel/mqueue.h>
#include <kernel/errno.h>
#include <kernel/io_uring.h>
#include <kernel/virtio_pci_block.h>
#include <kernel/virtio_pci_rng.h>
#include <kernel/virtio_pci_net.h>
#include <kernel/network.h>
#include <kernel/socket.h>
#include <kernel/ns16550.h>
#include <kernel/nvme.h>
#include <kernel/igb.h>

#define ROOT_DEVICES 8
static struct {
    struct kernel_heap heap;
    struct kernel_page_cache cache;
    struct kernel_vfs_mount mount;
    struct virtio_pci_block devices[ROOT_DEVICES];
    struct kernel_block_device partitions[ROOT_DEVICES][KERNEL_BLOCK_GPT_PARTITIONS];
    struct virtio_pci_rng rng;
    struct virtio_pci_net net;
    struct kernel_network *network;
    struct kernel_igb_rx *igb;
    struct ns16550_port *uart;
    struct ns16550_statistics uart_statistics;
    unsigned count,detected;
    struct kernel_exec_image image;
    struct kernel_files files;
    struct kernel_fs_context fs;
    struct kernel_elf64_source *source;
    struct kernel_open_file_description *file;
    struct kernel_elf64_source *interpreter_source;
    struct kernel_open_file_description *interpreter_file;
    uint64_t baseline;
    int live;
} root;
static struct arch_mmu_page_table table;
static int dma(const void *p,uint64_t size,uint64_t *address)
{ return arch_direct_map_va_to_pa((uintptr_t)p,size,address)==ARCH_DIRECT_MAP_STATUS_OK; }
static int start_rng(struct physical_page_allocator *allocator,struct pci_host *host)
{
    for(unsigned bdf=0;bdf<256;bdf++) {
        if(!virtio_pci_device_matches(host,bdf,4))continue;
        int error=virtio_pci_rng_start(&root.rng,host,bdf,allocator,la_timer_frequency());
        if(!error) {
            la_virt_puts("LA PCI RNG bdf=");la_virt_hex(bdf);
            la_virt_puts(" irq=");la_virt_hex(root.rng.pci.irq);la_virt_puts("\n");return 0;
        }
        la_virt_puts("LA RNG unavailable errno=");la_virt_hex((uint64_t)(int64_t)error);la_virt_puts("\n");
        if(root.rng.device.transport.context || root.rng.pci.function.host)return error;
    }
    return 0;
}

static int start_network(struct physical_page_allocator *allocator,struct pci_host *host)
{
    for(unsigned bdf=0;bdf<256;bdf++) {
        if(!virtio_pci_device_matches(host,bdf,1))continue;
        int error=virtio_pci_net_start(&root.net,host,bdf,allocator,la_timer_frequency());
        if(error)return error;
        la_virt_puts("LA PCI net bdf=");la_virt_hex(bdf);
        la_virt_puts(" irq=");la_virt_hex(root.net.pci.irq);la_virt_puts("\n");break;
    }
    if (!root.net.device.configured) {
        int error = kernel_igb_open_optional(&root.igb, host, &root.heap, allocator,
            la_timer_frequency());
        if (error) return error;
        if (root.igb)
            return kernel_network_igb_start(&root.network, &root.heap, root.igb,
                la_timer_frequency());
    }
    return kernel_network_start(&root.network,&root.heap,
        root.net.device.configured ? &root.net.device : 0,la_timer_frequency());
}

static void park_failed_reboot(const char *stage,int error) __attribute__((noreturn));
static void park_failed_reboot(const char *stage,int error)
{
    kernel_console_emergency_begin();
    la_virt_puts("BoarOS: reboot failed stage=");la_virt_puts(stage);
    la_virt_puts(" error=");la_virt_hex((uint64_t)(int64_t)error);
    la_virt_puts("; remaining owners retained; parked\n");
    la_virt_halt();
}

/* 文件、映像和 mount 仍是 I/O owner 时保留原字段，下一次只重试未完成项。 */
static int release_root(void)
{
    if((root.files.state==KERNEL_FILES_LIVE || root.files.state==KERNEL_FILES_CLEANUP) &&
       kernel_files_release(&root.files)!=KERNEL_FILES_STATUS_OK) return -KERNEL_EIO;
    if((root.fs.state==KERNEL_FS_CONTEXT_LIVE || root.fs.state==KERNEL_FS_CONTEXT_CLEANUP) &&
       kernel_fs_context_release(&root.fs)!=KERNEL_FS_CONTEXT_STATUS_OK) return -KERNEL_EIO;
    if((root.image.mm.state==KERNEL_MM_LIVE || root.image.mm.state==KERNEL_MM_CLEANUP) &&
       kernel_exec_image_cleanup(&root.heap,&root.image)!=KERNEL_EXEC_IMAGE_STATUS_OK) return -KERNEL_EIO;
    if(root.interpreter_source && kernel_elf64_source_release(&root.interpreter_source)!=KERNEL_ELF64_SOURCE_STATUS_OK) return -KERNEL_EIO;
    if(root.interpreter_file && kernel_open_file_release(&root.interpreter_file)!=KERNEL_OPEN_FILE_STATUS_OK) return -KERNEL_EIO;
    if(root.source && kernel_elf64_source_release(&root.source)!=KERNEL_ELF64_SOURCE_STATUS_OK) return -KERNEL_EIO;
    if(root.file && kernel_open_file_release(&root.file)!=KERNEL_OPEN_FILE_STATUS_OK) return -KERNEL_EIO;
    if(root.uart) {
        int stopped=ns16550_stop_report(&root.uart,&root.uart_statistics);
        if(stopped)return stopped;
        la_virt_puts("LA UART final irq=");la_virt_hex(root.uart_statistics.interrupts);
        la_virt_puts(" rx=");la_virt_hex(root.uart_statistics.received);
        la_virt_puts(" tx=");la_virt_hex(root.uart_statistics.transmitted);
        la_virt_puts(" overruns=");la_virt_hex(root.uart_statistics.overruns);
        la_virt_puts(" console-dropped=");la_virt_hex(root.uart_statistics.console_dropped);la_virt_puts("\n");
    }
    /* TTY已排空并停止，设备统计不会插进用户最后一次write。 */
    int mq_error=kernel_mqueue_shutdown();
    if(mq_error && mq_error!=-KERNEL_EBUSY)return mq_error;
    int had_network=root.network!=0;
    int network_error=kernel_network_stop(&root.network);
    if(network_error)return network_error;
    if (root.igb) {
        network_error = kernel_igb_rx_stop(root.igb);
        if (!network_error) network_error = kernel_igb_rx_destroy(root.igb);
        if (network_error) return network_error;
        root.igb = NULL;
    }
    if(root.net.device.transport.context || root.net.pci.function.host) {
        network_error=virtio_pci_net_stop(&root.net);
        if(network_error)return network_error;
    }
    if(root.rng.device.transport.context || root.rng.pci.function.host) {
        struct virtio_rng_device *rng=&root.rng.device;
        la_virt_puts("LA RNG final requests=");la_virt_hex(rng->requests);
        la_virt_puts(" bytes=");la_virt_hex(rng->bytes);
        la_virt_puts(" errors=");la_virt_hex(rng->errors);
        la_virt_puts(" timeouts=");la_virt_hex(rng->timeouts);la_virt_puts("\n");
        if(virtio_pci_rng_stop(&root.rng))return -KERNEL_EIO;
    }
    if(had_network) {
        uint64_t block_irqs=0;
        for (unsigned i = 0; i < root.count; ++i) {
            struct virtio_block_statistics statistics = {0};
            virtio_block_get_statistics(&root.devices[i].device, &statistics);
            block_irqs += statistics.interrupts;
        }
        la_virt_puts("BoarOS: mixed IRQ rng-bytes=");la_virt_hex(root.rng.device.bytes);
        la_virt_puts(" rng-errors=");la_virt_hex(root.rng.device.errors);
        la_virt_puts(" rng-timeouts=");la_virt_hex(root.rng.device.timeouts);
        la_virt_puts(" block-irqs=");la_virt_hex(block_irqs);la_virt_puts("\n");
    }
    kernel_process_acct_shutdown();
    int error = kernel_swap_shutdown();
    if (!error) error = kernel_vfs_disk_cleanup_pending();
    if(error) return error;
    if(root.mount.private_data) {
        error=kernel_loop_shutdown_mounts(&root.mount);
        if(!error) kernel_page_cache_stop_worker(&root.cache);
        if(!error) error=kernel_vfs_unmount(&root.mount);
        if(error) return error;
    }
    int mq_final=kernel_mqueue_shutdown();if(mq_final)return mq_final;
    int ipc_final=kernel_ipc_initial_shutdown();if(ipc_final)return ipc_final;
    int bpf_final=kernel_bpf_shutdown(&root.heap);if(bpf_final)return bpf_final;
    int cgroup_final=kernel_cgroup_shutdown(&root.heap);if(cgroup_final)return cgroup_final;
    int keys_final=kernel_keys_shutdown(&root.heap);if(keys_final)return keys_final;
    if((root.cache.state==KERNEL_PAGE_CACHE_LIVE || root.cache.state==KERNEL_PAGE_CACHE_CLEANUP) &&
       kernel_page_cache_destroy(&root.cache)!=KERNEL_PAGE_CACHE_STATUS_OK) return -KERNEL_EIO;
    while(root.count) {
        struct virtio_pci_block *device=&root.devices[root.count-1];
        for(unsigned p=0;p<KERNEL_BLOCK_GPT_PARTITIONS;p++) {
            struct kernel_block_device *child=&root.partitions[root.count-1][p];
            if(child->registered && kernel_block_unregister(child)) return -KERNEL_EBUSY;
        }
        if(device->device.block.registered && kernel_block_unregister(&device->device.block)) return -KERNEL_EBUSY;
        if(virtio_pci_block_destroy(device)!=VIRTIO_BLOCK_DRIVER_STATUS_OK) return -KERNEL_EIO;
        root.count--;
    }
    error = kernel_nvme_bus_stop();
    if (error) return error;
    if (kernel_hstate_shutdown(root.heap.page_allocator)) return -KERNEL_EBUSY;
    physical_page_drain_base_spares(root.heap.page_allocator);
    struct kernel_heap_statistics stats; kernel_heap_get_statistics(&root.heap,&stats);
    uint64_t available=physical_page_available(root.heap.page_allocator);
    if(stats.live_allocations || stats.current_pages || available!=root.baseline || pci_host_claimed(la_virt_pci_host())) {
        la_virt_puts("LA root baseline available=");la_virt_hex(available);
        la_virt_puts(" expected=");la_virt_hex(root.baseline);la_virt_puts(" heap-live=");la_virt_hex(stats.live_allocations);
        la_virt_puts(" heap-pages=");la_virt_hex(stats.current_pages);la_virt_puts("\n");
        if(kernel_reboot_action_requested()!=KERNEL_REBOOT_NONE)
            park_failed_reboot("ownership-baseline",-KERNEL_EIO);
        la_virt_fatal("root ownership baseline");
    }
    la_virt_puts("LA root owners released; pages=");la_virt_hex(available);la_virt_puts(" heap-live=0\n");
    return 0;
}
static int start_root(void);
static void cleanup_worker(void *unused)
{
    (void)unused; (void)arch_interrupt_save(); kernel_scheduler_register_cleanup();
    kernel_reboot_enable();
    int boot_error=start_root();
    if(boot_error) {
        la_virt_puts("LA root boot errno=");la_virt_hex((uint64_t)(int64_t)boot_error);la_virt_puts("\n");
        for(unsigned attempt=0;attempt<3;attempt++) {
            int cleanup=release_root();
            if(!cleanup) {
#if BOAROS_MAX_CPUS > 1
                la_smp_stop();
#endif
                la_virt_shutdown();
            }
            la_virt_puts("LA root cleanup errno=");la_virt_hex((uint64_t)(int64_t)cleanup);la_virt_puts("\n");
            if(attempt<2) kernel_scheduler_wait_cleanup(arch_time_read()+la_timer_frequency()/100);
        }
        la_virt_shutdown();
    }
    struct kernel_thread_completion init={0}; int reaped=0;unsigned cleanup_attempts=0;
    for(;;) {
        uintptr_t irq=arch_interrupt_save();
        struct kernel_thread_completion completion;enum kernel_scheduler_status status;
        do {
            status=kernel_scheduler_reap_one(&completion);
            if(status==KERNEL_SCHEDULER_STATUS_OK && root.live && !reaped &&
               completion.kind==KERNEL_THREAD_KIND_USER && completion.tid==1 && completion.tgid==1) { init=completion; reaped=1; }
        } while(status==KERNEL_SCHEDULER_STATUS_OK ||
                (status==KERNEL_SCHEDULER_STATUS_EMPTY && kernel_scheduler_reap_pending()));
        enum kernel_reboot_action action=kernel_reboot_action_requested();
        int stopping=reaped || action!=KERNEL_REBOOT_NONE;
        int pending=stopping && kernel_scheduler_stop_users();
        arch_interrupt_restore(irq);
        int deferred_mm_error=kernel_io_uring_mm_cleanup_pending()?kernel_io_uring_mm_cleanup():0;
        if(stopping && !pending && !deferred_mm_error) {
            int error=release_root();
            if(!error) {
#if BOAROS_MAX_CPUS > 1
                /* Unmount drains and joins the journal workers first. */
                la_smp_stop();
#endif
                if(action!=KERNEL_REBOOT_NONE) {
                    la_virt_puts("BoarOS: root owners released; reboot action=");
                    la_virt_puts(action==KERNEL_REBOOT_RESTART ? "restart" :
                        action==KERNEL_REBOOT_HALT ? "halt" : "poweroff");
                    la_virt_puts(" command=");la_virt_puts(kernel_reboot_command());la_virt_puts("\n");
                    if(action==KERNEL_REBOOT_RESTART)la_virt_restart();
                    if(action==KERNEL_REBOOT_HALT) {la_virt_puts("BoarOS: halted\n");la_virt_halt();}
                    la_virt_shutdown();
                }
                la_virt_puts("LA PID 1 exited reason=");la_virt_hex(init.reason);
                la_virt_puts(" status=");la_virt_hex(init.status);la_virt_puts("\n");
#if BOAROS_MAX_CPUS > 1
                la_smp_report();
#endif
                la_virt_shutdown();
            }
            la_virt_puts("LA root cleanup errno=");la_virt_hex((uint64_t)(int64_t)error);la_virt_puts("\n");
            if(++cleanup_attempts==3) {
                /* 永久 I/O 错误不靠无界重试恢复；保留仍有效的 mount/DMA owner 并明确停止。 */
                la_virt_puts("LA root cleanup retained mount=");la_virt_hex(root.mount.private_data!=0);
                la_virt_puts(" cache=");la_virt_hex(root.cache.record!=0);
                la_virt_puts(" devices=");la_virt_hex(root.count);
                la_virt_puts(" claims=");la_virt_hex(pci_host_claimed(la_virt_pci_host()));la_virt_puts("\n");
                if(action!=KERNEL_REBOOT_NONE)park_failed_reboot("root-cleanup",error);
                la_virt_shutdown();
            }
            irq=arch_interrupt_save();kernel_scheduler_wait_cleanup(arch_time_read()+la_timer_frequency()/100);arch_interrupt_restore(irq);
            continue;
        }
        if(status!=KERNEL_SCHEDULER_STATUS_EMPTY && status!=KERNEL_SCHEDULER_STATUS_BUSY &&
           status!=KERNEL_SCHEDULER_STATUS_RESOURCE_CLEANUP) {
            if(action!=KERNEL_REBOOT_NONE)park_failed_reboot("root-reaper",(int)status);
            la_virt_fatal("root reaper");
        }
        irq=arch_interrupt_save();kernel_scheduler_wait_cleanup(status==KERNEL_SCHEDULER_STATUS_RESOURCE_CLEANUP || deferred_mm_error ?
            arch_time_read()+la_timer_frequency()/100 : 0);arch_interrupt_restore(irq);
    }
}
static int prepare_init(void)
{
    if(kernel_fs_context_create(&root.fs,&root.mount,&root.heap)!=KERNEL_FS_CONTEXT_STATUS_OK) return -KERNEL_ENOMEM;
    KERNEL_FS_PATHS(paths, &root.fs);
    int error=0; enum kernel_open_file_status opened=kernel_open_file_create_executable(&root.heap,&root.mount,init_path,&root.file,&error);
    if(opened!=KERNEL_OPEN_FILE_STATUS_OK) return opened==KERNEL_OPEN_FILE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    if(error) return error;
    enum kernel_elf64_source_status source=kernel_elf64_source_create(&root.heap,&root.file,BOAROS_PAGE_SIZE,ARCH_ELF_MACHINE,&root.source);
    if(source!=KERNEL_ELF64_SOURCE_STATUS_OK) return source==KERNEL_ELF64_SOURCE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
        source==KERNEL_ELF64_SOURCE_STATUS_IO ? -KERNEL_EIO : -KERNEL_ENOEXEC;
    const char *interpreter=kernel_elf64_source_interpreter(root.source,0);
    if(interpreter) {
        opened=kernel_open_file_create_at(&root.heap,paths.cwd,
            paths.root,interpreter,&(const struct kernel_vfs_open_request){.flags=KERNEL_VFS_OPEN_FOLLOW | KERNEL_VFS_OPEN_EXECUTABLE},
            &root.interpreter_file, NULL,&error);
        if(opened!=KERNEL_OPEN_FILE_STATUS_OK)return opened==KERNEL_OPEN_FILE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
        if(error)return error;
        source=kernel_elf64_source_create_interpreter(&root.heap,&root.interpreter_file,BOAROS_PAGE_SIZE,
            ARCH_ELF_MACHINE,&root.interpreter_source);
        if(source!=KERNEL_ELF64_SOURCE_STATUS_OK)return source==KERNEL_ELF64_SOURCE_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
            source==KERNEL_ELF64_SOURCE_STATUS_IO ? -KERNEL_EIO : -KERNEL_ELIBBAD;
        if(kernel_elf64_source_interpreter(root.interpreter_source,0))return -KERNEL_ELIBBAD;
    }
    struct kernel_exec_image_request request={.executable_source=root.source,.interpreter_source=root.interpreter_source,
        .executable={init_path,sizeof(init_path)-1},.arguments=init_arguments,.argument_count=INIT_ARGUMENTS_COUNT,
        .environment=init_environment,.environment_count=INIT_ENVIRONMENT_COUNT};
    int64_t result=0;
    enum kernel_exec_image_status image=kernel_exec_image_prepare(&request,&root.heap,&root.image,&result);
    if(image!=KERNEL_EXEC_IMAGE_STATUS_OK) return result ? (int)result : -KERNEL_EIO;
    if(kernel_files_create(&root.files,&root.heap)!=KERNEL_FILES_STATUS_OK) return -KERNEL_ENOMEM;
    for(unsigned i=0;i<3;i++) {
        if(kernel_files_open_boot_console(&root.files,paths.root,i,&result)!=KERNEL_FILES_STATUS_OK) return -KERNEL_ENOMEM;
        if(result) return (int)result;
    }
    return 0;
}
static int start_root(void)
{
    struct physical_page_allocator *allocator=root.heap.page_allocator;
    struct pci_host *host=la_virt_pci_host();
    int error=root.detected>ROOT_DEVICES ? -KERNEL_ENOSPC : 0;
    for(unsigned bdf=0;!error && bdf<256;bdf++) {
        if(!virtio_pci_device_matches(host,bdf,2)) continue;
        struct virtio_pci_block *device=&root.devices[root.count];
        enum virtio_block_status status=virtio_pci_block_init(device,host,bdf,allocator,dma,la_timer_frequency());
        if(status!=VIRTIO_BLOCK_DRIVER_STATUS_OK) {
            /* 半成品也可能持有真实BAR；清理不能只遍历成功发布的块核心。 */
            if(device->pci.function.host)root.count++;
            error=status==VIRTIO_BLOCK_DRIVER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM :
                status==VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED ? -KERNEL_ENOTSUP : -KERNEL_EIO;
            break;
        }
        unsigned number=root.count++;
        if(kernel_block_register(&device->device.block,KERNEL_BLOCK_DEVICE_NUMBER(number))) error=-KERNEL_EBUSY;
        if(!error) error=kernel_block_scan_partitions(&device->device.block,root.partitions[number]);
    }
    if(!error && kernel_page_cache_init(&root.cache,&root.heap,allocator)!=KERNEL_PAGE_CACHE_STATUS_OK) error=-KERNEL_ENOMEM;
    if(!error) error=kernel_vfs_mount_root(&root.mount,&root.devices[0].device.block,&root.heap,&root.cache);
    if(!error) error=la_virt_uart_start(&root.uart,&root.heap,la_timer_frequency());
    if(!error) error=start_rng(allocator,host);
    if(!error) error=start_network(allocator,host);
    if (!error)
        error = kernel_nvme_bus_start(host, &root.heap, allocator,
                                      la_timer_frequency(), la_virt_nvme_multiqueue());
#if BOAROS_USER_SMP
    if(!error) error=kernel_socket_start_tcp_owners();
#endif
    if(!error) error=prepare_init();
    if(!error) error=kernel_page_cache_start_worker(&root.cache);
    if(error) return error;
    for(unsigned i=0;i<root.count;i++)
        if(!virtio_block_enable_irq(&root.devices[i].device,root.devices[i].pci.irq)) return -KERNEL_EIO;
    error=kernel_vfs_start_journal_worker(&root.mount);
    if(error) return error;
    /* 后台 I/O owner 就绪后才原子发布 PID 1，启动 OOM 从未留下半成品用户任务。 */
    enum kernel_scheduler_status created=kernel_user_thread_create(&root.image.mm,&root.files,&root.fs,
        root.image.entry,root.image.stack_pointer,root.image.thread_pointer);
    if(created!=KERNEL_SCHEDULER_STATUS_OK)
        return created==KERNEL_SCHEDULER_STATUS_NO_MEMORY ? -KERNEL_ENOMEM : -KERNEL_EIO;
    root.live=1;return 0;
}
int la_root_boot(struct physical_page_allocator *allocator)
{
    struct pci_host *host=la_virt_pci_host();
    for(unsigned bdf=0;bdf<256;bdf++) if(virtio_pci_device_matches(host,bdf,2)) root.detected++;
    if(!root.detected) return 0;
    table.allocator=allocator;table.state=ARCH_MMU_STATE_ACTIVE;
    if(kernel_heap_init(&root.heap,allocator,la_virt_physical_address)!=KERNEL_HEAP_STATUS_OK ||
       kernel_exec_image_bind(allocator,&table) || kernel_shm_init(&root.heap,allocator)!=KERNEL_SHM_STATUS_OK ||
       kernel_sem_init(&root.heap) ||
       kernel_msg_init(&root.heap) ||
       kernel_mqueue_init(&root.heap) ||
       !la_virt_irq_initialize()) la_virt_fatal("root environment");
    root.baseline=physical_page_available(allocator);
    if(kernel_thread_create(cleanup_worker,0)!=KERNEL_SCHEDULER_STATUS_OK) {
        la_virt_puts("LA root boot errno=0xfffffffffffffff4\n");
#if BOAROS_MAX_CPUS > 1
        la_smp_stop();
#endif
        if(release_root()) la_virt_fatal("root initial ownership");
        la_virt_shutdown();
    }
    /* 该永久可信栈在基线前分配，所有可停止的 I/O worker 与用户栈均计入回收。 */
    root.baseline=physical_page_available(allocator);
    if(la_timer_start(la_timer_frequency(),100)!=ARCH_TIMER_STATUS_OK) la_virt_fatal("root timer");
    arch_interrupt_restore(ARCH_INTERRUPT_ENABLE_MASK);
    for(;;) {
#if BOAROS_MAX_CPUS > 1
        la_smp_idle();
#else
        virtio_block_idle_poll();
        arch_cpu_wait();
#endif
    }
}
#if BOAROS_LA_CONTRACT
void la_user_contract(struct physical_page_allocator *);
#endif
void la_boot_tasks(struct physical_page_allocator *allocator)
{
    if (la_root_boot(allocator)) return;
#if BOAROS_LA_CONTRACT
    la_user_contract(allocator);
#else
    la_virt_fatal("root block device missing");
#endif
}
