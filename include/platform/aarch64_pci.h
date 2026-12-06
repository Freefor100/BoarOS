#ifndef BOAROS_PLATFORM_AARCH64_PCI_H
#define BOAROS_PLATFORM_AARCH64_PCI_H

#include <stdint.h>

struct dtb_boot_info;
struct physical_page_allocator;
struct pci_host;

#define AARCH64_PCI_ROOT_BUS_FUNCTIONS 256U

int aarch64_virt_pci_init(const struct dtb_boot_info *, struct physical_page_allocator *, uint32_t frequency);
struct pci_host *aarch64_virt_pci_host(void);
int aarch64_virt_pci_find_virtio(uint32_t id, unsigned first);
uint64_t aarch64_virt_pci_interrupts(void);
int aarch64_virt_pci_irqs_idle(void);

#endif
