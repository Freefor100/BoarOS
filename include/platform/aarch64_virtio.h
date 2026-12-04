#ifndef BOAROS_PLATFORM_AARCH64_VIRTIO_H
#define BOAROS_PLATFORM_AARCH64_VIRTIO_H

#include <kernel/virtio_block.h>

struct dtb_boot_info;
struct virtio_net_device;
struct virtio_rng_device;

/* Initialize the first present block transport. The caller enables its IRQ
 * after creating any owners that require interrupt-driven I/O. */
enum virtio_block_status aarch64_virtio_find_block(struct virtio_block_device *,
    const struct dtb_boot_info *, struct physical_page_allocator *, uint32_t frequency,
    uint32_t *irq);

/* Optional devices leave the owner empty when no slot matches. */
int aarch64_virtio_init_net(struct virtio_net_device *, const struct dtb_boot_info *,
                          struct physical_page_allocator *, uint32_t frequency);
int aarch64_virtio_start_rng(struct virtio_rng_device *, const struct dtb_boot_info *,
                           struct physical_page_allocator *, uint32_t frequency);

#endif
