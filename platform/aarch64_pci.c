#include <arch/aarch64/mmu.h>
#include <arch/bus.h>
#include <kernel/dtb.h>
#include <kernel/irq.h>
#include <kernel/virtio_pci.h>
#include <platform/aarch64_its.h>
#include <platform/aarch64_pci.h>
#include <platform/aarch64_smmuv3.h>
#include <platform/aarch64_virt.h>

enum { PCI_FIRST_IRQ = 35, PCI_IRQ_LINES = 4 };

static struct dtb_memory_range ecam;
static struct pci_host host;
static struct pci_irq_line {
    uint64_t active;
    uint64_t interrupts;
    struct { void (*handler)(void *); void *owner; } bindings[PCI_MAX_CLAIMS];
} irq_lines[PCI_IRQ_LINES];

_Static_assert(PCI_MAX_CLAIMS == 64, "PCI interrupt owner bitmap width");

static volatile uint8_t *config_address(uint16_t bdf, uint16_t offset, unsigned width)
{
    uint64_t address = ((uint64_t)bdf << 12) + offset;
    if (offset >= 4096 || width > 4096U - offset || address + width > ecam.size)
        return NULL;
    return aarch64_direct_pointer(ecam.base + address);
}

static uint32_t config_read(void *context, uint16_t bdf, uint16_t offset, unsigned width)
{
    (void)context;
    volatile uint8_t *p = config_address(bdf, offset, width);
    if (!p) return UINT32_MAX;
    if (width == 1) return *p;
    if (width == 2 && !(offset & 1U)) return *(volatile uint16_t *)p;
    if (width == 4 && !(offset & 3U)) return *(volatile uint32_t *)p;
    __builtin_trap();
}

static void config_write(void *context, uint16_t bdf, uint16_t offset, unsigned width, uint32_t value)
{
    (void)context;
    volatile uint8_t *p = config_address(bdf, offset, width);
    if (!p) __builtin_trap();
    if (width == 1) *p = (uint8_t)value;
    else if (width == 2 && !(offset & 1U)) *(volatile uint16_t *)p = (uint16_t)value;
    else if (width == 4 && !(offset & 3U)) *(volatile uint32_t *)p = value;
    else __builtin_trap();
    arch_io_barrier();
}

static volatile void *map_resource(void *context, uint64_t address, uint64_t size)
{
    (void)context;
    uint64_t end = host.memory_base + host.memory_size;
    if (!size || address < host.memory_base || address >= end || size > end - address) return NULL;
    return aarch64_direct_pointer(address);
}

static uint32_t interrupt_source(void *context, uint16_t bdf, uint8_t pin)
{
    (void)context;
    if (bdf >= AARCH64_PCI_ROOT_BUS_FUNCTIONS || pin < 1 || pin > PCI_IRQ_LINES) return 0;
    return PCI_FIRST_IRQ + ((bdf / 8 + pin - 1) % PCI_IRQ_LINES);
}

static void dispatch_interrupt(void *owner)
{
    struct pci_irq_line *line = owner;
    line->interrupts++;
    for (uint64_t bits = line->active; bits; bits &= bits - 1) {
        unsigned slot = (unsigned)__builtin_ctzll(bits);
        line->bindings[slot].handler(line->bindings[slot].owner);
    }
}

/* Root service registers and tears down all PCI devices on the boot CPU. */
static int register_interrupt(void *context, uint32_t source, void (*handler)(void *), void *owner)
{
    (void)context;
    unsigned index = source - PCI_FIRST_IRQ;
    if (index >= PCI_IRQ_LINES || !handler || !owner) return 0;
    struct pci_irq_line *line = &irq_lines[index];
    KERNEL_IRQ_SCOPE(irq);
    for (uint64_t bits = line->active; bits; bits &= bits - 1)
        if (line->bindings[__builtin_ctzll(bits)].owner == owner) return 0;
    if (line->active == UINT64_MAX) return 0;
    if (!line->active && !aarch64_virt_register_spi(source, 0, dispatch_interrupt, line)) return 0;
    unsigned slot = (unsigned)__builtin_ctzll(~line->active);
    line->bindings[slot].handler = handler;
    line->bindings[slot].owner = owner;
    line->active |= UINT64_C(1) << slot;
    return 1;
}

static void unregister_interrupt(void *context, uint32_t source, void *owner)
{
    (void)context;
    unsigned index = source - PCI_FIRST_IRQ;
    if (index >= PCI_IRQ_LINES || !owner) __builtin_trap();
    struct pci_irq_line *line = &irq_lines[index];
    KERNEL_IRQ_SCOPE(irq);
    for (uint64_t bits = line->active; bits; bits &= bits - 1) {
        unsigned slot = (unsigned)__builtin_ctzll(bits);
        if (line->bindings[slot].owner != owner) continue;
        line->active &= ~(UINT64_C(1) << slot);
        if (!line->active) aarch64_virt_unregister_spi(source, line);
        line->bindings[slot].handler = NULL;
        line->bindings[slot].owner = NULL;
        return;
    }
    __builtin_trap();
}

int aarch64_virt_pci_init(const struct dtb_boot_info *info, struct physical_page_allocator *allocator,
                          uint32_t frequency)
{
    if (!info->pci_ecam.size) return 1;
    ecam = info->pci_ecam;
    host = (struct pci_host){
        .read = config_read, .write = config_write, .map = map_resource,
        .interrupt_source = interrupt_source, .register_irq = register_interrupt,
        .unregister_irq = unregister_interrupt,
        .memory_base = info->pci_memory.base, .memory_size = info->pci_memory.size,
    };
    if (aarch64_its_configure(info, allocator)) {
        host.map_msi = aarch64_its_map;
        host.unmap_msi = aarch64_its_unmap;
    }
    if (!aarch64_smmuv3_start(info, allocator, aarch64_its_msi_address(), frequency)) return 0;
    if (info->pci_iommu_phandle) {
        host.dma_translated = 1;
        host.dma_attach = aarch64_smmuv3_attach;
        host.dma_map = aarch64_smmuv3_map;
        host.dma_unmap = aarch64_smmuv3_unmap;
    }
    return 1;
}

struct pci_host *aarch64_virt_pci_host(void)
{
    return ecam.size ? &host : NULL;
}

int aarch64_virt_pci_find_virtio(uint32_t id, unsigned first)
{
    if (ecam.size)
        for (unsigned bdf = first; bdf < AARCH64_PCI_ROOT_BUS_FUNCTIONS; ++bdf)
            if (virtio_pci_device_matches(&host, bdf, id)) return (int)bdf;
    return -1;
}

uint64_t aarch64_virt_pci_interrupts(void)
{
    uint64_t count = 0;
    for (unsigned i = 0; i < PCI_IRQ_LINES; ++i) count += irq_lines[i].interrupts;
    return count;
}

int aarch64_virt_pci_irqs_idle(void)
{
    for (unsigned i = 0; i < PCI_IRQ_LINES; ++i)
        if (irq_lines[i].active) return 0;
    return 1;
}
