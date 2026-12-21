#include <platform/loongarch_pci.h>
#include <platform/loongarch_virt.h>
#include <arch/context.h>
#include <arch/bus.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>
#include <kernel/pci_irq_route.h>
#include <arch/loongarch/smp.h>

/* Fixed QEMU v11.1 virt.h: ECAM 128 buses, low PCI memory aperture. */
#define ECAM_BASE UINT64_C(0x20000000)
#define ECAM_SIZE UINT64_C(0x08000000)
static uint32_t config_read(void *context,uint16_t bdf,uint16_t offset,unsigned width)
{
    (void)context;
    uint64_t address=((uint64_t)bdf<<12)+offset;
    if(offset>=4096 || width>4096U-offset || address+width>ECAM_SIZE) return UINT32_MAX;
    volatile void *p=(void *)(uintptr_t)(LA_UNCACHED_BASE+ECAM_BASE+address);
    if(width==1) return *(volatile uint8_t *)p;
    if(width==2 && !(offset&1)) return *(volatile uint16_t *)p;
    if(width==4 && !(offset&3)) return *(volatile uint32_t *)p;
    la_virt_fatal("PCI config width");
}
static void config_write(void *context,uint16_t bdf,uint16_t offset,unsigned width,uint32_t value)
{
    (void)context;
    uint64_t address=((uint64_t)bdf<<12)+offset;
    if(offset>=4096 || width>4096U-offset || address+width>ECAM_SIZE) la_virt_fatal("PCI config range");
    volatile void *p=(void *)(uintptr_t)(LA_UNCACHED_BASE+ECAM_BASE+address);
    if(width==1) *(volatile uint8_t *)p=value;
    else if(width==2 && !(offset&1)) *(volatile uint16_t *)p=value;
    else if(width==4 && !(offset&3)) *(volatile uint32_t *)p=value;
    else la_virt_fatal("PCI config width");
    arch_io_barrier();
}
static volatile void *map_resource(void *context,uint64_t address,uint64_t size)
{
    (void)context;
    if(!size || address<0x40000000 || address>=0x80000000 || size>0x80000000-address) return 0;
    return (void *)(uintptr_t)(LA_UNCACHED_BASE+address);
}
static uint32_t interrupt_source(void *context,uint16_t bdf,uint8_t pin)
{ (void)context;return !(bdf>>8) && pin>=1 && pin<=4 ? 16+(((bdf>>3)+pin-1)&3) : 0; }
static int register_interrupt(void *context,uint32_t source,void (*handler)(void *),void *owner)
{ (void)context;return la_virt_irq_register(source,handler,owner); }
static void unregister_interrupt(void *context,uint32_t source,void *owner)
{ (void)context;la_virt_irq_unregister(source,owner); }
static uint32_t map_msi(void *, uint16_t, unsigned, int, void (*)(void *), void *, uint64_t *, uint32_t *);
static void unmap_msi(void *, uint32_t, void *);
struct pci_host *la_virt_pci_host(void)
{
    static struct pci_host host;
    if(!host.read) {
        host.read=config_read;host.write=config_write;
        host.map=map_resource;host.interrupt_source=interrupt_source;
        host.register_irq=register_interrupt;host.unregister_irq=unregister_interrupt;
        host.map_msi=map_msi;host.unmap_msi=unmap_msi;
        host.memory_base=0x40000000;host.memory_size=0x40000000;
    }
    return &host;
}
static uint32_t iocsr_read(uint32_t address)
{ uint32_t value;__asm__ volatile("iocsrrd.w %0, %1":"=r"(value):"r"(address):"memory");return value; }
static void iocsr_write(uint32_t address,uint32_t value)
{ __asm__ volatile("iocsrwr.w %0, %1"::"r"(value),"r"(address):"memory"); }
static volatile uint32_t *pic(unsigned offset)
{ return (void *)(uintptr_t)(LA_UNCACHED_BASE+0x10000000+offset); }
enum {
    MSI_FIRST = 64, MSI_ROUTES = 64, MSI_TARGETS = 4,
    EXTIOI_IPMAP = 0x14c0, EXTIOI_ENABLE = 0x1600,
    EXTIOI_COREISR = 0x1800, EXTIOI_ROUTE = 0x1c00,
};
static const uint64_t pch_msi_address = UINT64_C(0x2ff00000);
static int initialized, dispatching[BOAROS_MAX_CPUS];
static struct pci_irq_route msi_routes[MSI_ROUTES];
static struct { void (*handle)(void *);void *owner; } handlers[32];
static uint32_t irq_slots[64];

int la_virt_irq_active(void)
{
    KERNEL_IRQ_SCOPE(irq);
    return dispatching[kernel_cpu_logical_id()];
}

void la_virt_msi_cpu_enable(void)
{
    uint64_t mask = 1U << 3, value = mask;
    __asm__ volatile("csrxchg %0,%1,4" : "+r"(value) : "r"(mask) : "memory");
}

static uint32_t map_msi(void *context, uint16_t bdf, unsigned event, int target,
    void (*handler)(void *), void *owner, uint64_t *address, uint32_t *data)
{
    (void)context;
    unsigned requested = target == PCI_MSIX_CPU_AUTO ? 0 : (unsigned)target;
    if (!initialized || requested >= kernel_cpu_get_boot_count()) return 0;
    /* The low nibble selects a core in the current EXTIOI mode. Keep a
     * separate vector per queue even when several vectors share a core. */
    unsigned cpu = requested % MSI_TARGETS;
#if BOAROS_MAX_CPUS > 1
    struct kernel_cpu *receiver = la_smp_cpu(cpu);
    if (!receiver) return 0;
    uint64_t hardware = receiver->hardware_id;
#else
    uint64_t hardware = kernel_cpu_current()->hardware_id;
#endif
    if (hardware >= MSI_TARGETS) return 0;
    /* Vectors remain bound to their original CPUs. The PCI table masks
     * the source at teardown; the same core can acknowledge a late write. */
    KERNEL_IRQ_SCOPE(irq);
    for (unsigned slot = cpu; slot < MSI_ROUTES; slot += MSI_TARGETS) {
        if (msi_routes[slot].owner) continue;
        unsigned vector = MSI_FIRST + slot;
        unsigned enable = EXTIOI_ENABLE + (vector / 32) * 4, bit = 1U << (vector % 32);
        uint32_t enabled = iocsr_read(enable);
        if (!(enabled & bit)) {
            unsigned route = EXTIOI_ROUTE + (vector & ~3U), shift = (vector % 4) * 8;
            uint32_t mapping = iocsr_read(route);
            iocsr_write(route, (mapping & ~(0xffU << shift)) | (1U << (hardware + shift)));
            iocsr_write(enable, enabled | bit);
            arch_io_barrier();
        }
        pci_irq_route_publish(&msi_routes[slot], bdf, event, cpu, handler, owner);
        *address = pch_msi_address;
        *data = vector;
        return vector;
    }
    return 0;
}

static void unmap_msi(void *context, uint32_t irq, void *owner)
{
    (void)context;
    if (irq - MSI_FIRST >= MSI_ROUTES) __builtin_trap();
    pci_irq_route_withdraw(&msi_routes[irq - MSI_FIRST], owner, la_virt_puts);
}

void la_virt_msi_dispatch(void)
{
    unsigned cpu = kernel_cpu_logical_id();
    if (dispatching[cpu]) __builtin_trap();
    dispatching[cpu] = 1;
    for (unsigned group = MSI_FIRST / 32; group < (MSI_FIRST + MSI_ROUTES) / 32; ++group) {
        unsigned offset = EXTIOI_COREISR + group * 4;
        uint32_t pending = iocsr_read(offset);
        if (!pending) continue;
        iocsr_write(offset, pending);
        arch_io_barrier();
        for (; pending; pending &= pending - 1) {
            kernel_cpu_interrupt_handled();
            pci_irq_route_dispatch(&msi_routes[group * 32 + __builtin_ctz(pending) - MSI_FIRST]);
        }
    }
    dispatching[cpu] = 0;
}

int la_virt_irq_initialize(void)
{
    if(initialized) return 0;
    /* 所有外设先 mask；映射完成、handler owner 发布后才单独打开。 */
    *pic(0x20)=UINT32_MAX;*pic(0x24)=UINT32_MAX;
    *pic(0x60)=0;*pic(0x64)=0;*pic(0x3e0)=0;*pic(0x3e4)=0;
    *pic(0x40)=UINT32_MAX;*pic(0x44)=UINT32_MAX;
    uint64_t misc,address=0x420;
    __asm__ volatile("iocsrrd.d %0, %1":"=r"(misc):"r"(address):"memory");
    misc=(misc|(UINT64_C(1)<<48))&~(UINT64_C(1)<<49);
    __asm__ volatile("iocsrwr.d %0, %1"::"r"(misc),"r"(address):"memory");
    for(unsigned i=0;i<8;i++) {iocsr_write(0x1600+i*4,0);iocsr_write(0x1800+i*4,UINT32_MAX);}
    iocsr_write(EXTIOI_IPMAP, 0x02020101); /* Legacy pins on HWI0, MSI on HWI1. */
    iocsr_write(EXTIOI_IPMAP + 4, 0x01010101);
    for(unsigned i=0;i<64;i++) iocsr_write(0x1c00+i*4,0x01010101);
    uint64_t mask=4,value=4;
    __asm__ volatile("csrxchg %0, %1, 4":"+r"(value):"r"(mask):"memory");
    la_virt_msi_cpu_enable();
    initialized=1;return 1;
}
int la_virt_irq_register(uint32_t source,void (*handle)(void *),void *owner)
{
    if(!initialized || source>=64 || !source || !handle || !owner) return 0;
    uintptr_t irq=arch_interrupt_save();unsigned slot=32;
    for(unsigned i=0;i<32;i++) {
        if(handlers[i].owner==owner) {arch_interrupt_restore(irq);return 0;}
        if(!handlers[i].owner) slot=i;
    }
    if(slot==32) {arch_interrupt_restore(irq);return 0;}
    handlers[slot].handle=handle;handlers[slot].owner=owner;
    irq_slots[source]|=UINT32_C(1)<<slot;
    *(volatile uint8_t *)((uintptr_t)pic(0x200)+source)=source;
    iocsr_write(0x1600+(source/32)*4,iocsr_read(0x1600+(source/32)*4)|(1U<<(source%32)));
    *pic(0x20+(source/32)*4)&=~(1U<<(source%32));
    arch_io_barrier();arch_interrupt_restore(irq);return 1;
}
void la_virt_irq_unregister(uint32_t source,void *owner)
{
    uintptr_t irq=arch_interrupt_save();
    unsigned found=32;
    uint32_t slots=source<64?irq_slots[source]:0;
    while(slots) {
        unsigned slot=(unsigned)__builtin_ctz(slots);
        if(handlers[slot].owner==owner) {found=slot;break;}
        slots&=slots-1;
    }
    if(found==32) la_virt_fatal("PCI interrupt owner");
    irq_slots[source]&=~(UINT32_C(1)<<found);
    if(!irq_slots[source]) {
        *pic(0x20+(source/32)*4)|=1U<<(source%32);
        iocsr_write(0x1600+(source/32)*4,iocsr_read(0x1600+(source/32)*4)&~(1U<<(source%32)));
    }
    handlers[found].owner=0;handlers[found].handle=0;arch_io_barrier();arch_interrupt_restore(irq);
}
void la_virt_irq_dispatch(void)
{
    if(!initialized || kernel_cpu_logical_id() || dispatching[0]) la_virt_fatal("external interrupt state");
    dispatching[0]=1;
    for(unsigned round=0;round<64;round++) {
        uint32_t pending[2]={iocsr_read(0x1800),iocsr_read(0x1804)};
        if(!(pending[0]|pending[1])) break;
        for(unsigned group=0;group<2;group++) {
            uint32_t bits=pending[group];
            while(bits) {
                unsigned bit=(unsigned)__builtin_ctz(bits),source=group*32+bit;bits&=bits-1;
                kernel_cpu_interrupt_handled();
                /* 共享 level pin 在逐设备 ISR 之间可能一直为高；mask/unmask 重新采样 intirr。 */
                *pic(0x20+group*4)|=1U<<bit;
                arch_io_barrier();
                iocsr_write(0x1800+group*4,1U<<bit);
                uint32_t remaining=UINT32_MAX,slots;
                while ((slots=irq_slots[source]&remaining)) {
                    unsigned slot=(unsigned)__builtin_ctz(slots);
                    uint32_t mask=UINT32_C(1)<<slot;
                    remaining=~(mask | (mask-1U));
                    handlers[slot].handle(handlers[slot].owner);
                }
                if(irq_slots[source]) *pic(0x20+group*4)&=~(1U<<bit);
                arch_io_barrier();
            }
        }
    }
    dispatching[0]=0;
}
