#ifndef BOAROS_PLATFORM_AARCH64_ITS_H
#define BOAROS_PLATFORM_AARCH64_ITS_H

#include <stdint.h>

struct dtb_boot_info;
struct physical_page_allocator;

#define AARCH64_LPI_FIRST 8192U

int aarch64_its_configure(const struct dtb_boot_info *, struct physical_page_allocator *);
/* The boot CPU owns the PCI routes. The device must be stopped before withdrawal. */
uint32_t aarch64_its_map(void *, uint16_t, unsigned, int, void (*)(void *), void *, uint64_t *, uint32_t *);
void aarch64_its_unmap(void *, uint32_t, void *);
int aarch64_its_handle(uint32_t);
int aarch64_its_stop(void);
uint64_t aarch64_its_msi_address(void);
uint64_t aarch64_its_interrupts(unsigned cpu);

#endif
