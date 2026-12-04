#include <arch/context.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/smp.h>
#include <arch/bus.h>
#include <arch/platform_io.h>
#include <arch/timer.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>
#include <platform/aarch64_virt.h>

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
    GICD_CONTROL = 0x000, GICD_TYPE = 0x004, GICD_ENABLE_SET = 0x100, GICD_ENABLE_CLEAR = 0x180,
    GICD_PENDING_CLEAR = 0x280, GICD_PRIORITY = 0x400, GICD_TARGETS = 0x800,
    GICD_CONFIGURATION = 0xc00, GICD_SGI = 0xf00,
    GICC_CONTROL = 0x00, GICC_PRIORITY_MASK = 0x04,
    GICC_ACKNOWLEDGE = 0x0c, GICC_END = 0x10, GICC_RUNNING_PRIORITY = 0x14,
    PHYSICAL_TIMER_IRQ = 30, GIC_SPI_BASE = 32, GIC_SPURIOUS_FIRST = 1020,
};

static volatile uint32_t *const distributor = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_GIC_DIST_BASE);
static volatile uint32_t *const cpu_interface = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_GIC_CPU_BASE);
static struct local_interrupts {
    uint64_t tick_period, tick_deadline, programmed_deadline;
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

#if defined(BOAROS_AARCH64_SCHEDULER)
void aarch64_dispatch_timer(uint64_t now, uint64_t elapsed, int from_user);
void aarch64_dispatch_device_irq(void);
#endif

int arch_external_interrupt_active(void)
{
    return local_interrupts()->ready && (cpu_interface[GICC_RUNNING_PRIORITY / 4] & 0xffU) != 0xffU;
}

#if BOAROS_MAX_CPUS == 1
static
#endif
void aarch64_virt_local_irq_init(void)
{
    struct local_interrupts *local = local_interrupts();
    uint32_t mask = UINT32_C(1) << PHYSICAL_TIMER_IRQ;
#if BOAROS_MAX_CPUS > 1
    mask |= (UINT32_C(1) << AARCH64_SGI_SCHEDULER) | (UINT32_C(1) << AARCH64_SGI_CONTEXT_SYNC);
#endif
    __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
    cpu_interface[GICC_CONTROL / 4] = 0;
    distributor[GICD_ENABLE_CLEAR / 4] = mask;
    distributor[GICD_PENDING_CLEAR / 4] = mask;
    volatile uint8_t *bytes = (volatile uint8_t *)distributor;
    bytes[GICD_PRIORITY + PHYSICAL_TIMER_IRQ] = 0x80;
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
}

void aarch64_virt_irq_init(void)
{
    distributor[GICD_CONTROL / 4] = 0;
    aarch64_virt_local_irq_init();
    distributor[GICD_CONTROL / 4] = 1;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
}

#if BOAROS_MAX_CPUS > 1
void aarch64_virt_local_irq_stop(void)
{
    __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
    cpu_interface[GICC_CONTROL / 4] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    local_interrupts()->ready = 0;
}

unsigned aarch64_virt_local_timer_interrupts(void)
{
    return __atomic_load_n(&local_interrupts()->timer_interrupts, __ATOMIC_RELAXED);
}

void aarch64_virt_send_ipi(unsigned logical, enum aarch64_virt_sgi sgi)
{
    uint8_t target = local_irqs[logical].target;
    if (!target || (target & (target - 1U))) __builtin_trap();
    /* Shared events must be visible before the GIC delivers the notification. */
    __asm__ volatile("dsb ishst" ::: "memory");
    distributor[GICD_SGI / 4] = ((uint32_t)target << 16) | sgi;
}
#endif

int aarch64_virt_register_spi(uint32_t source, int edge, void (*handler)(void *), void *owner)
{
    const unsigned slot = source - GIC_SPI_BASE;
    if (!local_irqs[0].ready || !handler || !owner || slot >= sizeof(spis) / sizeof(spis[0])) return 0;
    unsigned implemented = ((distributor[GICD_TYPE / 4] & 31U) + 1) * 32;
    if (source >= implemented) return 0;
    KERNEL_IRQ_SCOPE(irq);
    if (spis[slot].handler) return 0;
    uint32_t bit = UINT32_C(1) << (source % 32);
    distributor[GICD_ENABLE_CLEAR / 4 + source / 32] = bit;
    distributor[GICD_PENDING_CLEAR / 4 + source / 32] = bit;
    volatile uint8_t *bytes = (volatile uint8_t *)distributor;
    bytes[GICD_PRIORITY + source] = 0x80;
    bytes[GICD_TARGETS + source] = local_irqs[0].target;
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
        __asm__ volatile("msr cntp_cval_el0, %0\n\tmsr cntp_ctl_el0, %1\n\tisb"
                         :: "r"(next), "r"(UINT64_C(1)) : "memory");
    } else {
        __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
    }
    local->programmed_deadline = next;
}

void aarch64_virt_handle_irq(int from_user)
{
    uint32_t acknowledged = cpu_interface[GICC_ACKNOWLEDGE / 4];
    uint32_t source = acknowledged & 0x3ffU;
    if (source >= GIC_SPURIOUS_FIRST) return;
    struct local_interrupts *local = local_interrupts();
    uint64_t now = 0, elapsed = 0;
    int scheduler_due = 0;
    const unsigned slot = source - GIC_SPI_BASE;
    int device_handled = slot < sizeof(spis) / sizeof(spis[0]) && spis[slot].handler;
    if (source == PHYSICAL_TIMER_IRQ) {
        struct kernel_cpu *cpu = kernel_cpu_current();
        now = arch_time_read_ordered();
        if (deadline_reached(now, local->tick_deadline)) {
            elapsed = 1 + (now - local->tick_deadline) / local->tick_period;
            local->tick_deadline += elapsed * local->tick_period;
        }
        scheduler_due = deadline_reached(now, cpu->timer_deadline);
        if (scheduler_due) cpu->timer_deadline = 0;
        /* Lower the level-triggered source before completing the GIC interrupt. */
        program_next_timer(local, cpu->timer_deadline);
        __atomic_fetch_add(&local->timer_interrupts, 1U, __ATOMIC_RELAXED);
        kernel_cpu_interrupt_handled();
    } else if (device_handled) {
        kernel_cpu_interrupt_handled();
        spis[slot].handler(spis[slot].owner);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    cpu_interface[GICC_END / 4] = acknowledged;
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
    kernel_cpu_current()->timer_deadline = deadline;
    program_next_timer(local, deadline);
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
