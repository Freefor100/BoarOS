#ifndef BOAROS_KERNEL_PCI_H
#define BOAROS_KERNEL_PCI_H
#include <stdint.h>
#include <stddef.h>

enum pci_status { PCI_OK,PCI_INVALID,PCI_NOT_PRESENT,PCI_UNSUPPORTED,PCI_MALFORMED,PCI_NO_RESOURCE,PCI_STATE };
#define PCI_MAX_CLAIMS 64U
struct pci_host {
    void *context;
    uint32_t (*read)(void *,uint16_t,uint16_t,unsigned);
    void (*write)(void *,uint16_t,uint16_t,unsigned,uint32_t);
    volatile void *(*map)(void *,uint64_t,uint64_t);
    uint32_t (*interrupt_source)(void *,uint16_t,uint8_t);
    int (*register_irq)(void *,uint32_t,void (*)(void *),void *);
    void (*unregister_irq)(void *,uint32_t,void *);
    uint32_t (*map_msi)(void *,uint16_t,unsigned,int,void (*)(void *),void *,uint64_t *,uint32_t *);
    void (*unmap_msi)(void *,uint32_t,void *);
    int (*dma_attach)(void *,uint16_t,int isolated);
    int (*dma_map)(void *,uint16_t,uint64_t,unsigned);
    void (*dma_unmap)(void *,uint16_t,uint64_t,unsigned);
    uint64_t memory_base,memory_size;
    uint8_t dma_translated;
    struct { uint64_t address,size;const void *owner; } claims[PCI_MAX_CLAIMS];
};
struct pci_bar { uint64_t address,size; };
struct pci_function {
    struct pci_host *host;
    uint16_t bdf,command;
    uint32_t identity,saved_bars[6];
    struct pci_bar bars[6];
    uint8_t header_type,interrupt_pin,assigned;
};

/* Attach before enabling bus mastering. Maps cover driver-owned allocator
 * pages. The driver must stop every access before unmap and page release. */
static inline int pci_function_dma_attach(const struct pci_function *f,int isolated)
{ return f->host->dma_attach ? f->host->dma_attach(f->host->context,f->bdf,isolated) : 0; }
static inline int pci_function_dma_map(const struct pci_function *f,uint64_t physical,unsigned order)
{ return f->host->dma_map ? f->host->dma_map(f->host->context,f->bdf,physical,order) : 0; }
static inline void pci_function_dma_unmap(const struct pci_function *f,uint64_t physical,unsigned order)
{
    if (f->host->dma_unmap) f->host->dma_unmap(f->host->context,f->bdf,physical,order);
}
struct pci_cap_region { uint32_t offset,length;uint8_t bar; };
#define PCI_MSIX_MAX_VECTORS 9U
#define PCI_MSIX_CPU_AUTO (-1)
struct pci_msix_request {
    void (*handler)(void *);
    void *owner;
    int cpu;
};
struct pci_msix {
    volatile uint32_t *entry;
    void *owners[PCI_MSIX_MAX_VECTORS];
    uint32_t saved_entries[PCI_MSIX_MAX_VECTORS][4];
    uint32_t irqs[PCI_MSIX_MAX_VECTORS];
    uint16_t capability, original_control;
    unsigned count;
};
struct pci_virtio_caps {
    struct pci_cap_region common,notify,isr,device;
    uint32_t notify_multiplier;
};
enum pci_status pci_function_probe(struct pci_host *,uint16_t,struct pci_function *);
enum pci_status pci_virtio_capabilities(const struct pci_function *,struct pci_virtio_caps *);
/* Assigns memory BARs with PIO decode disabled; failure restores BAR/command owners. */
enum pci_status pci_function_assign(struct pci_function *);
/* Caller must first reset device/stop DMA and unregister its interrupt owner. */
enum pci_status pci_function_restore(struct pci_function *);
unsigned pci_msix_capacity(const struct pci_function *);
/* Borrows the first count vectors before the device can issue them.
 * Returns the first interrupt ID, or zero with no routes left installed. */
uint32_t pci_msix_enable(const struct pci_function *,struct pci_msix *,const struct pci_msix_request *,unsigned count);
/* The caller stops device notifications before masking and withdrawing the vectors. */
void pci_msix_disable(const struct pci_function *,struct pci_msix *);
unsigned pci_host_claimed(const struct pci_host *);
#endif
