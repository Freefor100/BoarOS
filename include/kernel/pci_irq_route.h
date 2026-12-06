#ifndef BOAROS_KERNEL_PCI_IRQ_ROUTE_H
#define BOAROS_KERNEL_PCI_IRQ_ROUTE_H

#include <kernel/cpu.h>
#include <stdint.h>

/* The platform owns allocation and keeps a vector tied to its receiver.
 * PCI masks the device before withdrawal. An interrupt already in flight
 * either acquires the published handler or is acknowledged without one. */
struct pci_irq_route {
    void (*handler)(void *);
    void *owner;
    uint64_t interrupts;
    unsigned state;
    uint16_t requester;
    uint8_t event, cpu;
};

enum { PCI_IRQ_LIVE = 1, PCI_IRQ_RUNNING = 2 };

static inline void pci_irq_route_publish(struct pci_irq_route *route, uint16_t requester,
    unsigned event, unsigned cpu, void (*handler)(void *), void *owner)
{
    route->handler = handler;
    route->owner = owner;
    route->interrupts = 0;
    route->requester = requester;
    route->event = event;
    route->cpu = cpu;
    __atomic_store_n(&route->state, PCI_IRQ_LIVE, __ATOMIC_RELEASE);
}

static inline void pci_irq_route_dispatch(struct pci_irq_route *route)
{
    unsigned live = PCI_IRQ_LIVE;
    if (!__atomic_compare_exchange_n(&route->state, &live, PCI_IRQ_LIVE | PCI_IRQ_RUNNING,
                                     0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return;
    if (kernel_cpu_current()->logical_id != route->cpu) __builtin_trap();
    ++route->interrupts;
    route->handler(route->owner);
    __atomic_fetch_and(&route->state, ~PCI_IRQ_RUNNING, __ATOMIC_RELEASE);
}

static inline void pci_irq_route_withdraw(struct pci_irq_route *route, void *owner,
                                         void (*puts)(const char *))
{
    if (route->owner != owner || !owner) __builtin_trap();
    __atomic_fetch_and(&route->state, ~PCI_IRQ_LIVE, __ATOMIC_ACQ_REL);
    while (__atomic_load_n(&route->state, __ATOMIC_ACQUIRE) & PCI_IRQ_RUNNING)
        __asm__ volatile("" ::: "memory");
    if (route->interrupts) {
        static const char hex[] = "0123456789abcdef";
        char line[] = "PCI MSI-X BDF 0x0000 event=0 CPU 0 interrupts=0x0000000000000000\n";
        for (unsigned i = 0; i < 4; ++i)
            line[sizeof("PCI MSI-X BDF 0x000") - 1 - i] = hex[(route->requester >> (4 * i)) & 15];
        line[sizeof("PCI MSI-X BDF 0x0000 event=") - 1] = '0' + route->event;
        line[sizeof("PCI MSI-X BDF 0x0000 event=0 CPU ") - 1] = '0' + route->cpu;
        for (unsigned i = 0; i < 16; ++i)
            line[sizeof(line) - 3 - i] = hex[(route->interrupts >> (4 * i)) & 15];
        puts(line);
    }
    route->owner = 0;
}
#endif
