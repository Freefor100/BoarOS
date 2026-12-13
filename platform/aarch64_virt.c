#include <arch/context.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/pmu.h>
#include <arch/aarch64/smp.h>
#include <arch/bus.h>
#include <arch/platform_io.h>
#include <arch/timer.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
#include <kernel/dtb.h>
#include <kernel/irq.h>
#include <platform/aarch64_virt.h>
#ifdef BOAROS_AARCH64_ROOT
#include <platform/aarch64_its.h>
#endif

#include <stdint.h>

enum {
    RTC_DATA = 0x00, RTC_MATCH = 0x04, RTC_LOAD = 0x08,
    RTC_IRQ_MASK = 0x10, RTC_IRQ_STATUS = 0x18, RTC_IRQ_CLEAR = 0x1c,
    RTC_ALARM_IRQ = 1,
};
#define RTC_SECOND_NS UINT64_C(1000000000)
static volatile uint32_t *const rtc = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_RTC_BASE);
static struct rtc_alarm_binding {
    void (*handler)(void *);
    void *owner;
    uint64_t interrupts;
} rtc_alarm;

int arch_rtc_read_ns(uint64_t *value)
{
    if (!value) return 1;
    *value = (uint64_t)rtc[RTC_DATA / 4] * RTC_SECOND_NS;
    return ARCH_RTC_STATUS_OK;
}

int arch_rtc_set_time(uint64_t ns, unsigned year, unsigned month, unsigned day,
    unsigned hour, unsigned minute, unsigned second)
{
    (void)year;
    (void)month;
    (void)day;
    (void)hour;
    (void)minute;
    (void)second;
    uint64_t seconds = ns / RTC_SECOND_NS;
    if (seconds > ARCH_RTC_MAX_SECONDS) return 1;
    rtc[RTC_LOAD / 4] = (uint32_t)seconds;
    arch_io_barrier();
    return ARCH_RTC_STATUS_OK;
}

static void rtc_disarm(void)
{
    rtc[RTC_IRQ_MASK / 4] = 0;
    rtc[RTC_IRQ_CLEAR / 4] = RTC_ALARM_IRQ;
    arch_io_barrier();
}

static void rtc_alarm_interrupt(void *owner)
{
    struct rtc_alarm_binding *alarm = owner;
    if (!(rtc[RTC_IRQ_STATUS / 4] & RTC_ALARM_IRQ)) return;
    rtc_disarm();
    alarm->interrupts++;
    alarm->handler(alarm->owner);
}

int arch_rtc_register_alarm(void (*handler)(void *), void *owner)
{
    KERNEL_IRQ_SCOPE(irq);
    if (!handler || !owner || rtc_alarm.handler) return 0;
    rtc_disarm();
    if (!aarch64_virt_register_spi(AARCH64_VIRT_RTC_IRQ, 0, rtc_alarm_interrupt, &rtc_alarm)) return 0;
    rtc_alarm.handler = handler;
    rtc_alarm.owner = owner;
    return 1;
}

int arch_rtc_arm_alarm(uint64_t ns)
{
    rtc_disarm();
    if (!ns) return 1;
    uint64_t seconds = ns / RTC_SECOND_NS;
    if (seconds > ARCH_RTC_MAX_SECONDS || seconds <= rtc[RTC_DATA / 4]) return 0;
    rtc[RTC_MATCH / 4] = (uint32_t)seconds;
    rtc[RTC_IRQ_MASK / 4] = RTC_ALARM_IRQ;
    arch_io_barrier();
    if (rtc[RTC_DATA / 4] < seconds || (rtc[RTC_IRQ_STATUS / 4] & RTC_ALARM_IRQ)) return 1;
    /* A deadline crossed while programming may miss the comparison until wraparound. */
    rtc_disarm();
    return 0;
}

uint64_t aarch64_virt_rtc_stop(void)
{
    KERNEL_IRQ_SCOPE(irq);
    if (rtc_alarm.handler) {
        rtc_disarm();
        aarch64_virt_unregister_spi(AARCH64_VIRT_RTC_IRQ, &rtc_alarm);
        rtc_alarm.handler = 0;
        rtc_alarm.owner = 0;
    }
    return rtc_alarm.interrupts;
}

enum {
    GICD_CONTROL = 0x000, GICD_TYPE = 0x004, GICD_GROUP = 0x080,
    GICD_ENABLE_SET = 0x100, GICD_ENABLE_CLEAR = 0x180,
    GICD_PENDING_CLEAR = 0x280, GICD_PRIORITY = 0x400, GICD_TARGETS = 0x800,
    GICD_ACTIVE_CLEAR = 0x380, GICD_CONFIGURATION = 0xc00, GICD_SGI = 0xf00, GICD_ROUTE = 0x6000,
    GICD_V3_GROUP1 = 1U << 1, GICD_V3_AFFINITY_ROUTING = 1U << 4,
    GICD_TYPE_RSS = 1U << 26, ICC_CONTROL_RSS = 1U << 18,
    GICR_CONTROL = 0x000, GICR_TYPE = 0x008, GICR_WAKER = 0x014,
    GICR_VLPIS = 1U << 1, GICR_LAST = 1U << 4, GICR_WRITE_PENDING = 1U << 3,
    GICR_PROCESSOR_SLEEP = 1U << 1, GICR_CHILDREN_ASLEEP = 1U << 2,
    GICR_SGI_FRAME = 0x10000, GICR_FRAME_PAIR = 2 * GICR_SGI_FRAME,
    GICC_CONTROL = 0x00, GICC_PRIORITY_MASK = 0x04,
    GICC_ACKNOWLEDGE = 0x0c, GICC_END = 0x10, GICC_RUNNING_PRIORITY = 0x14,
    VIRTUAL_PMU_IRQ = 23, VIRTUAL_TIMER_IRQ = 27, GIC_SPI_BASE = 32, GIC_SPURIOUS_FIRST = 1020,
};
#define GICD_WRITE_PENDING (UINT32_C(1) << 31)

static volatile uint32_t *distributor, *cpu_interface;
static const struct dtb_arm_gic *gic;
static struct local_interrupts {
    uint64_t tick_period, tick_deadline, programmed_deadline;
    uint64_t affinity, sgi_target;
    volatile uint32_t *redistributor;
    unsigned timer_interrupts;
    uint8_t target, ready;
} __attribute__((aligned(64))) local_irqs[BOAROS_MAX_CPUS];
static struct spi_binding {
    void (*handler)(void *);
    void *owner;
} spis[AARCH64_VIRT_VIRTIO_IRQ_BASE + AARCH64_VIRT_VIRTIO_SLOTS - GIC_SPI_BASE];

static struct local_interrupts *local_interrupts(void)
{
#if BOAROS_MAX_CPUS > 1
    return &local_irqs[kernel_cpu_current()->logical_id];
#else
    return &local_irqs[0];
#endif
}

volatile uint32_t *aarch64_virt_redistributor(unsigned logical)
{
    return logical < BOAROS_MAX_CPUS ? local_irqs[logical].redistributor : 0;
}

#if defined(BOAROS_AARCH64_SCHEDULER)
void aarch64_dispatch_timer(uint64_t now, uint64_t elapsed, int from_user);
void aarch64_dispatch_device_irq(void);
#endif

int arch_external_interrupt_active(void)
{
    if (!local_interrupts()->ready) return 0;
    uint64_t priority;
    if (gic->version == 3) __asm__ volatile("mrs %0, icc_rpr_el1" : "=r"(priority));
    else priority = cpu_interface[GICC_RUNNING_PRIORITY / 4];
    return (priority & 0xffU) != 0xffU;
}

static int gic_wait(volatile uint32_t *reg, uint32_t mask, uint32_t value)
{
    if ((*reg & mask) == value) return 1;
    uint64_t timer_frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(timer_frequency));
    uint64_t start = arch_time_read();
    do {
        if ((*reg & mask) == value) return 1;
    } while (arch_time_read() - start < timer_frequency / 10U);
    return 0;
}

static unsigned gic_spi_limit(void)
{
    unsigned count = ((distributor[GICD_TYPE / 4] & 31U) + 1) * 32;
    return count < GIC_SPURIOUS_FIRST ? count : GIC_SPURIOUS_FIRST;
}

static int gic_v3_dist_init(void)
{
    volatile uint32_t *control = &distributor[GICD_CONTROL / 4];
    uint32_t disabled = *control & ~(GICD_WRITE_PENDING | 3U);
    *control = disabled;
    if (!gic_wait(control, GICD_WRITE_PENDING, 0)) return 0;
    unsigned limit = gic_spi_limit();
    for (unsigned source = GIC_SPI_BASE; source < limit; source += 32) {
        distributor[GICD_GROUP / 4 + source / 32] = UINT32_MAX;
        distributor[GICD_ENABLE_CLEAR / 4 + source / 32] = UINT32_MAX;
        distributor[GICD_PENDING_CLEAR / 4 + source / 32] = UINT32_MAX;
        distributor[GICD_ACTIVE_CLEAR / 4 + source / 32] = UINT32_MAX;
    }
    if (!gic_wait(control, GICD_WRITE_PENDING, 0)) return 0;
    *control = disabled | GICD_V3_AFFINITY_ROUTING;
    if (!gic_wait(control, GICD_WRITE_PENDING | GICD_V3_AFFINITY_ROUTING, GICD_V3_AFFINITY_ROUTING)) return 0;
    *control = disabled | GICD_V3_AFFINITY_ROUTING | GICD_V3_GROUP1;
    return gic_wait(control, GICD_WRITE_PENDING | GICD_V3_GROUP1, GICD_V3_GROUP1);
}

static volatile uint32_t *gic_v3_find_redistributor(uint64_t affinity)
{
    uint32_t packed = ((affinity >> 8) & 0xff000000U) | (affinity & 0xffffffU);
    for (unsigned i = 0; i < gic->redistributor_count; ++i) {
        const struct dtb_memory_range *region = &gic->redistributors[i];
        for (uint64_t offset = 0; offset <= region->size - GICR_FRAME_PAIR;) {
            volatile uint32_t *base = aarch64_direct_pointer(region->base + offset);
            uint64_t type = *(volatile uint64_t *)((uintptr_t)base + GICR_TYPE);
            uint64_t frame_size = (type & GICR_VLPIS ? 2U : 1U) * GICR_FRAME_PAIR;
            uint64_t step = gic->redistributor_stride ? gic->redistributor_stride : frame_size;
            if (frame_size > region->size - offset || step < frame_size) break;
            if ((type >> 32) == packed) return base;
            if ((type & GICR_LAST) || step > region->size - offset) break;
            offset += step;
        }
    }
    return 0;
}

static int gic_v3_local_init(struct local_interrupts *local, uint32_t mask)
{
    local->affinity = kernel_cpu_current()->hardware_id & AARCH64_MPIDR_AFFINITY;
    volatile uint32_t *rd = gic_v3_find_redistributor(local->affinity);
    if (!rd) return 0;
    uint64_t features, sre;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(features));
    if (((features >> 24) & 15U) == 0) return 0;
    __asm__ volatile("mrs %0, icc_sre_el1" : "=r"(sre));
    sre |= 1U;
    __asm__ volatile("msr icc_sre_el1, %0\n\tisb\n\tmrs %0, icc_sre_el1" : "+r"(sre) :: "memory");
    if (!(sre & 1U)) return 0;
    __asm__ volatile("msr icc_igrpen1_el1, xzr\n\tisb" ::: "memory");
    rd[GICR_WAKER / 4] &= ~GICR_PROCESSOR_SLEEP;
    if (!gic_wait(&rd[GICR_WAKER / 4], GICR_CHILDREN_ASLEEP, 0)) return 0;
    volatile uint32_t *sgi = rd + GICR_SGI_FRAME / 4;
    sgi[GICD_ENABLE_CLEAR / 4] = UINT32_MAX;
    sgi[GICD_PENDING_CLEAR / 4] = UINT32_MAX;
    sgi[GICD_ACTIVE_CLEAR / 4] = UINT32_MAX;
    sgi[GICD_GROUP / 4] = UINT32_MAX;
    if (!gic_wait(&rd[GICR_CONTROL / 4], GICR_WRITE_PENDING, 0)) return 0;
    sgi[(GICD_CONFIGURATION + 4) / 4] &= ~((3U << (2 * (VIRTUAL_TIMER_IRQ - 16))) |
                                          (3U << (2 * (VIRTUAL_PMU_IRQ - 16))));
    volatile uint8_t *bytes = (volatile uint8_t *)sgi;
    for (uint32_t enabled = mask; enabled; enabled &= enabled - 1)
        bytes[GICD_PRIORITY + __builtin_ctz(enabled)] = 0x80;
    sgi[GICD_ENABLE_SET / 4] = mask;
    __asm__ volatile("dsb sy\n\tmsr icc_ctlr_el1, xzr\n\tmsr icc_bpr1_el1, xzr\n\t"
                     "msr icc_pmr_el1, %0\n\tmsr icc_igrpen1_el1, %1\n\tisb"
                     :: "r"(UINT64_C(0xff)), "r"(UINT64_C(1)) : "memory");
    local->redistributor = rd;
#if BOAROS_MAX_CPUS > 1
    uint64_t aff0 = local->affinity & 0xffU;
    if (aff0 >= 16) {
        uint64_t control;
        __asm__ volatile("mrs %0, icc_ctlr_el1" : "=r"(control));
        if (!(control & ICC_CONTROL_RSS) || !(distributor[GICD_TYPE / 4] & GICD_TYPE_RSS)) return 0;
    }
    local->sgi_target = (((local->affinity >> 32) & 0xffU) << 48) |
        ((aff0 >> 4) << 44) | (((local->affinity >> 16) & 0xffU) << 32) |
        (((local->affinity >> 8) & 0xffU) << 16) | (UINT64_C(1) << (aff0 & 15U));
#endif
    return 1;
}

#if BOAROS_MAX_CPUS == 1
static
#endif
int aarch64_virt_local_irq_init(void)
{
    struct local_interrupts *local = local_interrupts();
    uint32_t mask = UINT32_C(1) << VIRTUAL_TIMER_IRQ;
#if defined(BOAROS_AARCH64_SCHEDULER)
    mask |= UINT32_C(1) << VIRTUAL_PMU_IRQ;
#endif
#if BOAROS_MAX_CPUS > 1
    mask |= (UINT32_C(1) << AARCH64_SGI_SCHEDULER) | (UINT32_C(1) << AARCH64_SGI_CONTEXT_SYNC);
#endif
    __asm__ volatile("msr cntv_ctl_el0, xzr\n\tisb" ::: "memory");
    if (gic->version == 3) {
        local->ready = gic_v3_local_init(local, mask);
        return local->ready;
    }
    cpu_interface[GICC_CONTROL / 4] = 0;
    distributor[GICD_ENABLE_CLEAR / 4] = mask;
    distributor[GICD_PENDING_CLEAR / 4] = mask;
    volatile uint8_t *bytes = (volatile uint8_t *)distributor;
    bytes[GICD_PRIORITY + VIRTUAL_TIMER_IRQ] = 0x80;
#if defined(BOAROS_AARCH64_SCHEDULER)
    distributor[(GICD_CONFIGURATION + 4) / 4] &= ~(3U << (2 * (VIRTUAL_PMU_IRQ - 16)));
    bytes[GICD_PRIORITY + VIRTUAL_PMU_IRQ] = 0x80;
#endif
#if BOAROS_MAX_CPUS > 1
    bytes[GICD_PRIORITY + AARCH64_SGI_SCHEDULER] = 0x80;
    bytes[GICD_PRIORITY + AARCH64_SGI_CONTEXT_SYNC] = 0x80;
#endif
    local->target = bytes[GICD_TARGETS];
    cpu_interface[GICC_PRIORITY_MASK / 4] = 0xff;
    distributor[GICD_ENABLE_SET / 4] = mask;
    cpu_interface[GICC_CONTROL / 4] = 1;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    local->ready = 1;
    return 1;
}

int aarch64_virt_irq_init(const struct dtb_arm_gic *configuration)
{
    gic = configuration;
    distributor = aarch64_direct_pointer(gic->distributor.base);
    if (gic->version == 3) return gic_v3_dist_init() && aarch64_virt_local_irq_init();
    cpu_interface = aarch64_direct_pointer(gic->cpu_interface.base);
    distributor[GICD_CONTROL / 4] = 0;
    if (!aarch64_virt_local_irq_init()) return 0;
    distributor[GICD_CONTROL / 4] = 1;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    return 1;
}

#if BOAROS_MAX_CPUS > 1
void aarch64_virt_local_irq_stop(void)
{
    __asm__ volatile("msr cntv_ctl_el0, xzr\n\tisb" ::: "memory");
    struct local_interrupts *local = local_interrupts();
    if (gic->version == 3) {
        __asm__ volatile("msr icc_igrpen1_el1, xzr\n\tisb" ::: "memory");
        volatile uint32_t *rd = local->redistributor;
        rd[GICR_WAKER / 4] |= GICR_PROCESSOR_SLEEP;
        if (!gic_wait(&rd[GICR_WAKER / 4], GICR_CHILDREN_ASLEEP, GICR_CHILDREN_ASLEEP)) __builtin_trap();
    } else cpu_interface[GICC_CONTROL / 4] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    local->ready = 0;
}

unsigned aarch64_virt_local_timer_interrupts(void)
{
    return __atomic_load_n(&local_interrupts()->timer_interrupts, __ATOMIC_RELAXED);
}

unsigned aarch64_virt_send_ipis(unsigned targets, enum aarch64_virt_sgi sgi)
{
    unsigned sent = 0;
    /* Shared events must be visible before the GIC delivers the notification. */
    __asm__ volatile("dsb ishst" ::: "memory");
    if (gic->version == 3) {
        const uint64_t affinity_mask = ~UINT64_C(0xffff);
        while (targets) {
            uint64_t target = local_irqs[__builtin_ctz(targets)].sgi_target;
            if (!target) __builtin_trap();
            targets &= targets - 1U;
            sent++;
            /* Target-list bits can be combined only within the same
             * affinity and range-selector group. */
            unsigned remaining = targets;
            while (remaining) {
                const unsigned logical = __builtin_ctz(remaining);
                uint64_t next = local_irqs[logical].sgi_target;
                if (!next) __builtin_trap();
                remaining &= remaining - 1U;
                if ((target & affinity_mask) != (next & affinity_mask)) continue;
                target |= next;
                targets &= ~(1U << logical);
                sent++;
            }
            __asm__ volatile("msr icc_sgi1r_el1, %0" :: "r"(target | ((uint64_t)sgi << 24)) : "memory");
        }
        __asm__ volatile("isb" ::: "memory");
    } else {
        uint32_t target_list = 0;
        while (targets) {
            uint8_t target = local_irqs[__builtin_ctz(targets)].target;
            if (!target || (target & (target - 1U))) __builtin_trap();
            targets &= targets - 1U;
            target_list |= target;
            sent++;
        }
        distributor[GICD_SGI / 4] = (target_list << 16) | sgi;
    }
    return sent;
}
#endif

int aarch64_virt_register_spi(uint32_t source, int edge, void (*handler)(void *), void *owner)
{
    const unsigned slot = source - GIC_SPI_BASE;
    if (!local_irqs[0].ready || !handler || !owner || slot >= sizeof(spis) / sizeof(spis[0])) return 0;
    if (source >= gic_spi_limit()) return 0;
    KERNEL_IRQ_SCOPE(irq);
    if (spis[slot].handler) return 0;
    uint32_t bit = UINT32_C(1) << (source % 32);
    distributor[GICD_ENABLE_CLEAR / 4 + source / 32] = bit;
    if (gic->version == 3 && !gic_wait(&distributor[GICD_CONTROL / 4], GICD_WRITE_PENDING, 0)) return 0;
    distributor[GICD_PENDING_CLEAR / 4 + source / 32] = bit;
    volatile uint8_t *bytes = (volatile uint8_t *)distributor;
    bytes[GICD_PRIORITY + source] = 0x80;
    if (gic->version == 3) {
        volatile uint64_t *route = (volatile uint64_t *)(bytes + GICD_ROUTE);
        route[source] = local_irqs[0].affinity;
    } else bytes[GICD_TARGETS + source] = local_irqs[0].target;
    unsigned shift = 2 * (source % 16);
    unsigned config = GICD_CONFIGURATION / 4 + source / 16;
    distributor[config] = (distributor[config] & ~(3U << shift)) | ((edge ? 2U : 0U) << shift);
    spis[slot] = (struct spi_binding){handler, owner};
    __asm__ volatile("dsb sy" ::: "memory");
    distributor[GICD_ENABLE_SET / 4 + source / 32] = bit;
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}

void aarch64_virt_unregister_spi(uint32_t source, void *owner)
{
    const unsigned slot = source - GIC_SPI_BASE;
    KERNEL_IRQ_SCOPE(irq);
    if (slot >= sizeof(spis) / sizeof(spis[0]) || !owner || spis[slot].owner != owner)
        __builtin_trap();
    uint32_t bit = UINT32_C(1) << (source % 32);
    distributor[GICD_ENABLE_CLEAR / 4 + source / 32] = bit;
    if (gic->version == 3 && !gic_wait(&distributor[GICD_CONTROL / 4], GICD_WRITE_PENDING, 0)) __builtin_trap();
    distributor[GICD_PENDING_CLEAR / 4 + source / 32] = bit;
    __asm__ volatile("dsb sy" ::: "memory");
    spis[slot] = (struct spi_binding){0};
}

static int deadline_reached(uint64_t now, uint64_t deadline)
{
    return deadline && (int64_t)(now - deadline) >= 0;
}

static void program_next_timer(struct local_interrupts *local, uint64_t scheduler_deadline)
{
    uint64_t next = local->tick_deadline;
    if (scheduler_deadline && (!next || (int64_t)(scheduler_deadline - next) < 0))
        next = scheduler_deadline;
    if (next == local->programmed_deadline) return;
    if (next) {
        __asm__ volatile("msr cntv_cval_el0, %0\n\tmsr cntv_ctl_el0, %1\n\tisb"
                         :: "r"(next), "r"(UINT64_C(1)) : "memory");
    } else {
        __asm__ volatile("msr cntv_ctl_el0, xzr\n\tisb" ::: "memory");
    }
    local->programmed_deadline = next;
}

void aarch64_virt_handle_irq(const struct arch_trap_frame *user_frame, uint64_t pc)
{
    const int from_user = user_frame != 0;
#if !defined(BOAROS_AARCH64_SCHEDULER)
    (void)pc;
#endif
    const int v3 = gic->version == 3;
    uint64_t acknowledged;
    if (v3) __asm__ volatile("mrs %0, icc_iar1_el1\n\tdsb sy" : "=r"(acknowledged) :: "memory");
    else acknowledged = cpu_interface[GICC_ACKNOWLEDGE / 4];
    uint32_t source = acknowledged & (v3 ? 0xffffffU : 0x3ffU);
    if (source >= GIC_SPURIOUS_FIRST && source <= 1023U) return;
    struct local_interrupts *local = local_interrupts();
    uint64_t now = 0, elapsed = 0;
    int scheduler_due = 0;
    const unsigned slot = source - GIC_SPI_BASE;
    int device_handled = slot < sizeof(spis) / sizeof(spis[0]) && spis[slot].handler;
    if (source == VIRTUAL_TIMER_IRQ) {
        struct kernel_cpu *cpu = kernel_cpu_current();
        now = arch_time_read_ordered();
        if (deadline_reached(now, local->tick_deadline)) {
            elapsed = 1 + (now - local->tick_deadline) / local->tick_period;
            local->tick_deadline += elapsed * local->tick_period;
        }
        scheduler_due = deadline_reached(now, cpu->timer_deadline);
        if (scheduler_due) kernel_cpu_publish_timer(cpu, 0);
        /* Lower the level-triggered source before completing the GIC interrupt. */
        program_next_timer(local, cpu->timer_deadline);
        __atomic_fetch_add(&local->timer_interrupts, 1U, __ATOMIC_RELAXED);
        kernel_cpu_interrupt_handled();
    }
#if defined(BOAROS_AARCH64_SCHEDULER)
    else if (source == VIRTUAL_PMU_IRQ) {
        kernel_cpu_interrupt_handled();
        aarch64_pmu_interrupt(pc, user_frame);
        device_handled = 1;
    }
#endif
    else if (device_handled) {
        kernel_cpu_interrupt_handled();
        spis[slot].handler(spis[slot].owner);
    }
#ifdef BOAROS_AARCH64_ROOT
    else if (source >= AARCH64_LPI_FIRST && aarch64_its_handle(source)) {
        kernel_cpu_interrupt_handled();
        device_handled = 1;
    }
#endif
    __asm__ volatile("dsb sy" ::: "memory");
    if (v3) __asm__ volatile("msr icc_eoir1_el1, %0\n\tisb" :: "r"((uint64_t)source) : "memory");
    else cpu_interface[GICC_END / 4] = (uint32_t)acknowledged;
#if BOAROS_MAX_CPUS > 1
    if (source == AARCH64_SGI_CONTEXT_SYNC) {
        __asm__ volatile("dsb sy" ::: "memory");
        kernel_cpu_interrupt_handled();
        aarch64_smp_receive_context_sync();
        return;
    }
    if (source == AARCH64_SGI_SCHEDULER) {
        __asm__ volatile("dsb sy" ::: "memory");
        aarch64_smp_receive_ipi();
        aarch64_dispatch_device_irq();
        return;
    }
#endif
#if defined(BOAROS_AARCH64_SCHEDULER)
    if (local->tick_period && (elapsed || scheduler_due)) {
        /* The run queue may select a different stack. Finish the GIC first. */
        __asm__ volatile("dsb sy" ::: "memory");
        aarch64_dispatch_timer(now, elapsed, from_user);
    } else if (local->tick_period && device_handled) {
        __asm__ volatile("dsb sy" ::: "memory");
        aarch64_dispatch_device_irq();
    }
#else
    (void)from_user;
#endif
}

enum arch_timer_status arch_timer_set_scheduler_deadline(uint64_t deadline)
{
    KERNEL_IRQ_SCOPE(irq);
    struct local_interrupts *local = local_interrupts();
    if (!local->ready) return ARCH_TIMER_STATUS_NOT_STARTED;
    program_next_timer(local, deadline);
    kernel_cpu_publish_timer(kernel_cpu_current(), deadline);
    return ARCH_TIMER_STATUS_OK;
}

enum arch_timer_status aarch64_timer_start(uint32_t frequency, uint32_t ticks_per_second)
{
    if (!ticks_per_second || frequency < ticks_per_second) return ARCH_TIMER_STATUS_INVALID_FREQUENCY;
    KERNEL_IRQ_SCOPE(irq);
    struct local_interrupts *local = local_interrupts();
    if (!local->ready) return ARCH_TIMER_STATUS_NOT_STARTED;
    if (local->tick_period) return ARCH_TIMER_STATUS_ALREADY_STARTED;
    local->tick_period = frequency / ticks_per_second;
    local->tick_deadline = arch_time_read_ordered() + local->tick_period;
    program_next_timer(local, kernel_cpu_current()->timer_deadline);
    return ARCH_TIMER_STATUS_OK;
}

int aarch64_virt_timer_check(uint64_t frequency)
{
    struct local_interrupts *local = local_interrupts();
    unsigned before = __atomic_load_n(&local->timer_interrupts, __ATOMIC_RELAXED);
    uint64_t start = arch_time_read_ordered();
    uint64_t deadline = start + frequency / 1000U;
    if (arch_timer_set_scheduler_deadline(deadline)) return 0;
    uintptr_t irq = arch_interrupt_save();
    arch_interrupt_restore(irq | ARCH_INTERRUPT_ENABLE_MASK);

    while (__atomic_load_n(&local->timer_interrupts, __ATOMIC_RELAXED) == before &&
           arch_time_read_ordered() - start < frequency / 10U) {}

    (void)arch_interrupt_save();
    (void)arch_timer_set_scheduler_deadline(0);
    arch_interrupt_restore(irq);
    return __atomic_load_n(&local->timer_interrupts, __ATOMIC_RELAXED) == before + 1;
}
