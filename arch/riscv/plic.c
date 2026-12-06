#include <arch/riscv/context.h>
#include <arch/riscv/plic.h>
#include <arch/bus.h>
#include <arch/riscv/memory_layout.h>
#include <kernel/cpu.h>
#include <kernel/dtb.h>
#include <kernel/irq.h>
#include <kernel/pci.h>
#include <kernel/pci_irq_route.h>
#include <arch/riscv/virt_uart.h>
#include <stddef.h>
#define PLIC_MAX_SOURCES 1023U
static int dispatching[BOAROS_MAX_CPUS];
int riscv_plic_in_interrupt(void)
{
#if BOAROS_MAX_CPUS > 1
    if (riscv_imsic_enabled()) {
        KERNEL_IRQ_SCOPE(irq);
        return dispatching[kernel_cpu_current()->logical_id];
    }
    /* The PLIC backend dispatches device interrupts only on CPU 0. */
    if (kernel_cpu_current()->logical_id) return 0;
#endif
    return dispatching[0];
}

static struct {
    volatile unsigned char *base;
    uint64_t size, enable, claim;
    uint32_t sources;
    struct { void (*handle)(void *); void *owner; } handlers[PLIC_MAX_SOURCES + 1];
} plic;
static volatile uint32_t *reg(uint64_t offset)
{
    if (offset > plic.size || plic.size - offset < 4) __builtin_trap();
    return (volatile uint32_t *)(plic.base + offset);
}
enum {
    APLIC_DOMAINCFG = 0, APLIC_IE = 1U << 8, APLIC_MSI_MODE = 1U << 2,
    APLIC_SOURCECFG = 4, APLIC_LEVEL_HIGH = 6,
    APLIC_SETIE = 0x1edc, APLIC_CLRIE = 0x1fdc, APLIC_SETIP = 0x1cdc,
    APLIC_TARGET = 0x3004, APLIC_HART_SHIFT = 18,
    IMSIC_EIDELIVERY = 0x70, IMSIC_EITHRESHOLD = 0x72, IMSIC_EIE0 = 0xc0,
    IMSIC_FIRST_PCI = 128, IMSIC_PCI_ROUTES = 64,
};
static struct {
    uint64_t page[BOAROS_MAX_CPUS];
    unsigned boot_index;
    struct pci_irq_route routes[IMSIC_PCI_ROUTES];
} imsic;

int riscv_imsic_enabled(void)
{
    return imsic.page[0] != 0;
}

static void imsic_write(unsigned selector, uint64_t value)
{
    __asm__ volatile("csrw 0x150, %0; csrw 0x151, %1" :: "r"(selector), "r"(value) : "memory");
}

void riscv_imsic_cpu_enable(void)
{
    if (!riscv_imsic_enabled()) return;
    unsigned cpu = kernel_cpu_current()->logical_id;
    uint64_t pci_ids = 0;
    for (unsigned slot = cpu; slot < IMSIC_PCI_ROUTES; slot += BOAROS_MAX_CPUS)
        pci_ids |= UINT64_C(1) << slot;

    /* APLIC pin sources target logical CPU 0. Each CPU keeps its PCI IDs
     * enabled to acknowledge late messages after a device has masked MSI-X. */
    imsic_write(IMSIC_EIDELIVERY, 0);
    imsic_write(IMSIC_EIE0, cpu ? 0 : UINT64_MAX & ~UINT64_C(1));
    imsic_write(IMSIC_EIE0 + 2, cpu ? 0 : UINT64_MAX);
    imsic_write(IMSIC_EIE0 + 4, pci_ids);
    imsic_write(IMSIC_EITHRESHOLD, 0);
    imsic_write(IMSIC_EIDELIVERY, 1);
    __asm__ volatile("csrs sie, %0" :: "r"(1UL << 9) : "memory");
}

int riscv_aia_init(const struct dtb_irq_info *info, const struct dtb_cpu_info *cpus)
{
    if (plic.base || !info->aplic.base || !info->source_count ||
        info->source_count >= IMSIC_FIRST_PCI || !info->imsic.base ||
        info->aplic.size < APLIC_TARGET + info->source_count * 4U ||
        info->imsic_ids < IMSIC_FIRST_PCI + IMSIC_PCI_ROUTES - 1 ||
        cpus->count != kernel_cpu_get_boot_count()) return 0;

    for (unsigned cpu = 0; cpu < cpus->count; ++cpu) {
        unsigned file = 0;
        while (file < info->imsic_count && cpus->hart_ids[cpu] != info->imsic_harts[file]) ++file;
        if (file == info->imsic_count) return 0;
        imsic.page[cpu] = info->imsic.base + file * UINT64_C(4096);
        if (!cpu) imsic.boot_index = file;
    }
    plic.base = (void *)(uintptr_t)(RISCV_KERNEL_MMIO_BASE + info->aplic.base);
    plic.size = info->aplic.size;
    plic.sources = info->source_count;
    *reg(APLIC_DOMAINCFG) = APLIC_MSI_MODE;
    for (unsigned irq = 1; irq <= plic.sources; ++irq) {
        *reg(APLIC_CLRIE) = irq;
        *reg(APLIC_SOURCECFG + (irq - 1) * 4) = 0;
    }
    *reg(APLIC_DOMAINCFG) = APLIC_MSI_MODE | APLIC_IE;
    arch_io_barrier();
    riscv_imsic_cpu_enable();
    return 1;
}

uint32_t riscv_imsic_map(void *context, uint16_t bdf, unsigned event, int target,
    void (*handler)(void *), void *owner, uint64_t *address, uint32_t *data)
{
    (void)context;
    unsigned cpu = target == PCI_MSIX_CPU_AUTO ? 0 : (unsigned)target;
    if (cpu >= kernel_cpu_get_boot_count() || !imsic.page[cpu]) return 0;
    KERNEL_IRQ_SCOPE(irq);
    for (unsigned slot = cpu; slot < IMSIC_PCI_ROUTES; slot += BOAROS_MAX_CPUS) {
        if (imsic.routes[slot].owner) continue;
        pci_irq_route_publish(&imsic.routes[slot], bdf, event, cpu, handler, owner);
        *address = imsic.page[cpu];
        *data = IMSIC_FIRST_PCI + slot;
        return *data;
    }
    return 0;
}

void riscv_imsic_unmap(void *context, uint32_t irq, void *owner)
{
    (void)context;
    if (irq - IMSIC_FIRST_PCI >= IMSIC_PCI_ROUTES) __builtin_trap();
    pci_irq_route_withdraw(&imsic.routes[irq - IMSIC_FIRST_PCI], owner, virt_uart_puts);
}

static void imsic_dispatch(void)
{
    for (unsigned n = 0; n < IMSIC_FIRST_PCI + IMSIC_PCI_ROUTES; ++n) {
        unsigned top;
        __asm__ volatile("csrrw %0, 0x15c, zero" : "=r"(top) :: "memory");
        unsigned irq = top >> 16;
        if (!irq) return;
        kernel_cpu_interrupt_handled();
        if (irq - IMSIC_FIRST_PCI < IMSIC_PCI_ROUTES) {
            pci_irq_route_dispatch(&imsic.routes[irq - IMSIC_FIRST_PCI]);
        } else if (irq <= plic.sources && plic.handlers[irq].handle) {
            plic.handlers[irq].handle(plic.handlers[irq].owner);
            /* A high level must be sampled again after the handler's device writes. */
            arch_io_barrier();
            *reg(APLIC_SETIP) = irq;
        }
    }
}

int riscv_plic_init(volatile void *base, uint64_t size, uint32_t context, uint32_t sources)
{
    uint64_t enable = 0x2000ULL + (uint64_t)context * 0x80;
    uint64_t threshold = 0x200000ULL + (uint64_t)context * 0x1000;
    if (!base || plic.base || !sources || sources > PLIC_MAX_SOURCES ||
        size < threshold + 8 || size < enable + 0x80) return 0;
    plic.base = base; plic.size = size; plic.sources = sources;
    plic.enable = enable; plic.claim = threshold + 4;
    for (uint32_t i = 0; i <= sources / 32; i++) *reg(enable + i * 4) = 0;
    *reg(threshold) = 0;
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    __asm__ volatile("csrs sie, %0" :: "r"((uintptr_t)1 << 9) : "memory");
    return 1;
}
int riscv_plic_register(uint32_t source, void (*handle)(void *), void *owner)
{
    uintptr_t irq = riscv_interrupt_save();
    if (!plic.base || !source || source > plic.sources || !handle || !owner ||
        plic.handlers[source].handle) { riscv_interrupt_restore(irq); return 0; }
    plic.handlers[source].handle = handle; plic.handlers[source].owner = owner;
    if (riscv_imsic_enabled()) {
        *reg(APLIC_SOURCECFG + (source - 1) * 4) = APLIC_LEVEL_HIGH;
        *reg(APLIC_TARGET + (source - 1) * 4) = (imsic.boot_index << APLIC_HART_SHIFT) | source;
        *reg(APLIC_SETIP) = source;
        *reg(APLIC_SETIE) = source;
    } else {
        *reg(source * 4) = 1;
        *reg(plic.enable + (source / 32) * 4) |= 1U << (source % 32);
    }
    __asm__ volatile("fence iorw, iorw" ::: "memory");
    riscv_interrupt_restore(irq);
    return 1;
}
void riscv_plic_unregister(uint32_t source, void *owner)
{
    uintptr_t irq = riscv_interrupt_save();
    if (!source || source > plic.sources || plic.handlers[source].owner != owner) __builtin_trap();
    if (riscv_imsic_enabled()) {
        *reg(APLIC_CLRIE) = source;
        *reg(APLIC_SOURCECFG + (source - 1) * 4) = 0;
        arch_io_barrier();
    } else {
        *reg(plic.enable + (source / 32) * 4) &= ~(1U << (source % 32));
    }
    plic.handlers[source].handle = 0; plic.handlers[source].owner = 0;
    riscv_interrupt_restore(irq);
}
void riscv_plic_dispatch(void)
{
    unsigned cpu = kernel_cpu_current()->logical_id;
    if (!plic.base || dispatching[cpu]) __builtin_trap();
    dispatching[cpu] = 1;
    if (riscv_imsic_enabled()) {
        imsic_dispatch();
        dispatching[cpu] = 0;
        return;
    }
    /* Every claimed source is completed even if it was disabled meanwhile. */
    for (uint32_t n = 0; n <= plic.sources; n++) {
        uint32_t source = *reg(plic.claim);
        if (!source) { dispatching[cpu] = 0; return; }
        if (source > plic.sources) __builtin_trap();
        kernel_cpu_interrupt_handled();
        if (plic.handlers[source].handle)
            plic.handlers[source].handle(plic.handlers[source].owner);
        else *reg(plic.enable + (source / 32) * 4) &= ~(1U << (source % 32));
        __asm__ volatile("fence iorw, iorw" ::: "memory");
        *reg(plic.claim) = source;
    }
    dispatching[cpu] = 0;
}
