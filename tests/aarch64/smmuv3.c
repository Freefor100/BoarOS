#include <arch/bus.h>
#include <arch/timer.h>
#include <kernel/pci.h>
#include <kernel/physical_page.h>

enum { EDU = 0x11e81234, DMA_BUFFER = 0x40000, DMA_START = 1, DMA_TO_GUEST = 2 };
enum { DMA_SOURCE = 0x80, DMA_TARGET = 0x88, DMA_LENGTH = 0x90, DMA_COMMAND = 0x98 };

static volatile uint64_t *start_edu(struct pci_host *host, unsigned bdf, struct pci_function *function)
{
    if (pci_function_probe(host, bdf, function) || function->identity != EDU || pci_function_assign(function))
        return 0;
    return host->map(host->context, function->bars[0].address, function->bars[0].size);
}

static int transfer(volatile uint64_t *device, uint64_t source, uint64_t target, unsigned direction, uint32_t frequency)
{
    device[DMA_SOURCE / 8] = source;
    device[DMA_TARGET / 8] = target;
    device[DMA_LENGTH / 8] = sizeof(uint32_t);
    arch_dma_barrier();
    device[DMA_COMMAND / 8] = DMA_START | direction;
    uint64_t deadline = arch_time_read() + 2ULL * frequency;
    while (device[DMA_COMMAND / 8] & DMA_START)
        if ((int64_t)(arch_time_read() - deadline) >= 0) return 0;
    arch_dma_barrier();
    return 1;
}

int aarch64_test_smmuv3(struct pci_host *host, struct physical_page_allocator *allocator, uint32_t frequency)
{
    if (!host || !host->dma_translated) return 1;
    struct pci_function a = {0}, b = {0};
    volatile uint64_t *first = start_edu(host, 0x08, &a), *second = start_edu(host, 0x10, &b);
    if (!first || !second) return 2;
    uint64_t a_page, b_page;
    void *a_data, *b_data;
    if (physical_page_allocate_order(allocator, 0, &a_page) || physical_page_allocate_order(allocator, 0, &b_page) ||
        physical_page_map_owned(allocator, a_page, &a_data) || physical_page_map_owned(allocator, b_page, &b_data)) return 3;
    volatile uint32_t *a_value = a_data, *b_value = b_data;
    const uint32_t a_pattern = UINT32_C(0xd9cbd121), b_pattern = UINT32_C(0x91985e07);
    *a_value = a_pattern;
    *b_value = b_pattern;

    /* Before attachment the device has no valid stream entry. */
    host->write(host->context, a.bdf, 4, 2, (a.command | 6U) & ~1U);
    if (!transfer(first, DMA_BUFFER, a_page, DMA_TO_GUEST, frequency) || *a_value != a_pattern) return 4;
    host->write(host->context, a.bdf, 4, 2, (a.command | 2U) & ~5U);
    if (pci_function_dma_attach(&a, 1) || pci_function_dma_attach(&b, 1) ||
        pci_function_dma_map(&a, a_page, 0) || pci_function_dma_map(&b, b_page, 0)) return 5;
    host->write(host->context, a.bdf, 4, 2, (a.command | 6U) & ~1U);
    host->write(host->context, b.bdf, 4, 2, (b.command | 6U) & ~1U);

    if (!transfer(first, a_page, DMA_BUFFER, 0, frequency) ||
        !transfer(second, b_page, DMA_BUFFER, 0, frequency)) return 6;
    *a_value = *b_value = 0;
    if (!transfer(first, DMA_BUFFER, a_page, DMA_TO_GUEST, frequency) || *a_value != a_pattern ||
        !transfer(second, DMA_BUFFER, b_page, DMA_TO_GUEST, frequency) || *b_value != b_pattern) return 7;
    if (!transfer(first, DMA_BUFFER, b_page, DMA_TO_GUEST, frequency) || *b_value != b_pattern) return 8;

    pci_function_dma_unmap(&a, a_page, 0);
    *a_value = 0;
    if (!transfer(first, DMA_BUFFER, a_page, DMA_TO_GUEST, frequency) || *a_value) return 9;
    pci_function_dma_unmap(&b, b_page, 0);
    if (pci_function_restore(&a) != PCI_OK || pci_function_restore(&b) != PCI_OK ||
        physical_page_release_order(allocator, a_page, 0) || physical_page_release_order(allocator, b_page, 0)) return 10;
    return 0;
}
