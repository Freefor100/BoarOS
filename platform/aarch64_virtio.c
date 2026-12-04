#include <arch/task.h>
#include <kernel/dtb.h>
#include <kernel/virtio_mmio.h>
#include <platform/aarch64_virt.h>
#include <platform/aarch64_virtio.h>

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

enum virtio_block_status aarch64_virtio_find_block(struct virtio_block_device *device,
    const struct dtb_boot_info *info, struct physical_page_allocator *allocator,
    uint32_t frequency, uint32_t *irq)
{
    if (!device || device->state || !info || !allocator || !frequency || !irq ||
        info->virtio_mmio_count > DTB_MAX_VIRTIO_MMIO_RANGES) return VIRTIO_BLOCK_DRIVER_STATUS_INVALID;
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
            virtio_mmio_read32(registers, 8) != 2)
            continue;
        struct virtio_transport transport = {0};
        if (virtio_mmio_transport_initialize(&transport, registers, range->size, 2,
                register_irq, unregister_irq) != VIRTIO_OK)
            return VIRTIO_BLOCK_DRIVER_STATUS_UNSUPPORTED;
        enum virtio_block_status status = virtio_block_init(device, &transport, allocator,
            dma_address, frequency);
        if (!status) *irq = AARCH64_VIRT_VIRTIO_IRQ_BASE + offset / AARCH64_VIRT_VIRTIO_STRIDE;
        return status;
    }
    return VIRTIO_BLOCK_DRIVER_STATUS_NOT_BLOCK;
}
