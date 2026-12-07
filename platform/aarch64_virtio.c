#include <arch/task.h>
#include <kernel/dtb.h>
#include <kernel/errno.h>
#include <kernel/virtio_mmio.h>
#include <kernel/virtio_net.h>
#include <kernel/virtio_rng.h>
#include <platform/aarch64_virt.h>
#include <platform/aarch64_virtio.h>

enum { DEVICE_NET = 1, DEVICE_BLOCK = 2, DEVICE_RNG = 4 };

static int dma_address(const void *pointer, uint64_t size, uint64_t *physical)
{
    return arch_direct_map_va_to_pa((uintptr_t)pointer, size, physical) == ARCH_DIRECT_MAP_STATUS_OK;
}

static int register_irq(void *context, uint32_t source, void (*handler)(void *), void *owner)
{
    (void)context;
    /* QEMU virt's VirtIO transports use rising-edge interrupts. */
    return aarch64_virt_register_spi(source, 1, handler, owner);
}

static void unregister_irq(void *context, uint32_t source, void *owner)
{
    (void)context;
    aarch64_virt_unregister_spi(source, owner);
}

static int find_transport(const struct dtb_boot_info *info, uint32_t id,
                          struct virtio_transport *transport, uint32_t *irq)
{
    if (!info || info->virtio_mmio_count > DTB_MAX_VIRTIO_MMIO_RANGES) return -KERNEL_EINVAL;
    for (unsigned i = 0; i < info->virtio_mmio_count; ++i) {
        const struct dtb_memory_range *range = &info->virtio_mmio[i];
        uint64_t offset = range->base - AARCH64_VIRT_VIRTIO_BASE;
        /* Device-tree windows select transports. The QEMU virt slot index
         * determines the corresponding GIC interrupt for this platform. */
        if (offset >= AARCH64_VIRT_VIRTIO_STRIDE * AARCH64_VIRT_VIRTIO_SLOTS ||
            offset % AARCH64_VIRT_VIRTIO_STRIDE || range->size != AARCH64_VIRT_VIRTIO_STRIDE)
            continue;
        volatile void *registers = aarch64_direct_pointer(range->base);
        if (virtio_mmio_read32(registers, 0) != UINT32_C(0x74726976) ||
            virtio_mmio_read32(registers, 8) != id)
            continue;
        if (virtio_mmio_transport_initialize(transport, registers, range->size, id,
                register_irq, unregister_irq) != VIRTIO_OK)
            return -KERNEL_ENOTSUP;
        *irq = AARCH64_VIRT_VIRTIO_IRQ_BASE + offset / AARCH64_VIRT_VIRTIO_STRIDE;
        return 0;
    }
    return -KERNEL_ENODEV;
}

enum virtio_block_status aarch64_virtio_find_block(struct virtio_block_device *device,
    const struct dtb_boot_info *info, struct physical_page_allocator *allocator,
    uint32_t frequency, uint32_t *irq)
{
    if (!device || device->state || !allocator || !frequency || !irq)
        return VIRTIO_BLOCK_DRIVER_STATUS_INVALID;
    struct virtio_transport transport = {0};
    uint32_t source;
    int error = find_transport(info, DEVICE_BLOCK, &transport, &source);
    if (error == -KERNEL_ENODEV) return VIRTIO_BLOCK_DRIVER_STATUS_NOT_BLOCK;
    if (error == -KERNEL_EINVAL) return VIRTIO_BLOCK_DRIVER_STATUS_INVALID;
    if (error) return VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED;
    enum virtio_block_status status = virtio_block_init(device, &transport, allocator,
        dma_address, frequency);
    if (!status) *irq = source;
    return status;
}

int aarch64_virtio_init_net(struct virtio_net_device *device, const struct dtb_boot_info *info,
                          struct physical_page_allocator *allocator, uint32_t frequency)
{
    struct virtio_transport transport = {0};
    uint32_t irq;
    int error = find_transport(info, DEVICE_NET, &transport, &irq);
    if (error == -KERNEL_ENODEV) return 0;
    return error ? error : virtio_net_init(device, &transport, allocator, frequency, irq);
}

int aarch64_virtio_start_rng(struct virtio_rng_device *device, const struct dtb_boot_info *info,
                           struct physical_page_allocator *allocator, uint32_t frequency)
{
    struct virtio_transport transport = {0};
    uint32_t irq;
    int error = find_transport(info, DEVICE_RNG, &transport, &irq);
    if (error == -KERNEL_ENODEV) return 0;
    return error ? error : virtio_rng_start(device, &transport, allocator, frequency, irq);
}
