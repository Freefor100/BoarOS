#ifndef BOAROS_PLATFORM_AARCH64_SMMUV3_H
#define BOAROS_PLATFORM_AARCH64_SMMUV3_H

#include <stdint.h>

struct dtb_boot_info;
struct physical_page_allocator;
int aarch64_smmuv3_start(const struct dtb_boot_info *, struct physical_page_allocator *,
                        uint64_t doorbell, uint32_t frequency);
int aarch64_smmuv3_attach(void *, uint16_t bdf, int isolated);
int aarch64_smmuv3_map(void *, uint16_t bdf, uint64_t physical, unsigned order);
void aarch64_smmuv3_unmap(void *, uint16_t bdf, uint64_t physical, unsigned order);
int aarch64_smmuv3_stop(void);

#endif
