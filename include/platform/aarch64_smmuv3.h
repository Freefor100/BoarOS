#ifndef BOAROS_PLATFORM_AARCH64_SMMUV3_H
#define BOAROS_PLATFORM_AARCH64_SMMUV3_H

#include <stdint.h>

struct dtb_boot_info;
struct physical_page_allocator;
struct pci_host;

int aarch64_smmuv3_start(const struct dtb_boot_info *, struct physical_page_allocator *,
                        struct pci_host *, uint64_t doorbell, uint32_t frequency);
int aarch64_smmuv3_stop(void);

#endif
