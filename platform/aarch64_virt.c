#include <arch/context.h>
#include <arch/aarch64/mmu.h>
#include <arch/platform_io.h>
#include <arch/timer.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
#include <kernel/irq.h>
#include <platform/aarch64_virt.h>

#include <stdint.h>

enum {
    UART_DATA = 0x00, UART_FLAGS = 0x18, UART_DIVISOR_INT = 0x24,
    UART_DIVISOR_FRAC = 0x28, UART_LINE_CONTROL = 0x2c, UART_CONTROL = 0x30,
    UART_INTERRUPT_MASK = 0x38, UART_INTERRUPT_CLEAR = 0x44,
    UART_BUSY = 1U << 3, UART_RX_EMPTY = 1U << 4, UART_TX_FULL = 1U << 5,
    UART_8BIT = 3U << 5, UART_FIFO = 1U << 4, UART_ENABLE = 1U,
    UART_TX_ENABLE = 1U << 8, UART_RX_ENABLE = 1U << 9,
};

static volatile uint32_t *const uart = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_UART_BASE);

void aarch64_virt_console_init(void)
{
    while (uart[UART_FLAGS / 4] & UART_BUSY) {}
    uart[UART_CONTROL / 4] = 0;
    uart[UART_INTERRUPT_MASK / 4] = 0;
    uart[UART_INTERRUPT_CLEAR / 4] = 0x7ff;
    /* QEMU virt supplies a 24 MHz UART clock. Set 115200 baud, 8N1. */
    uart[UART_DIVISOR_INT / 4] = 13;
    uart[UART_DIVISOR_FRAC / 4] = 1;
    uart[UART_LINE_CONTROL / 4] = UART_8BIT | UART_FIFO;
    uart[UART_CONTROL / 4] = UART_ENABLE | UART_TX_ENABLE | UART_RX_ENABLE;
}

void kernel_console_putc(char character)
{
    if (character == '\n') kernel_console_putc('\r');
    while (uart[UART_FLAGS / 4] & UART_TX_FULL) {}
    uart[UART_DATA / 4] = (unsigned char)character;
}

void aarch64_virt_puts(const char *message)
{
    while (*message) kernel_console_putc(*message++);
}

unsigned arch_uart_rx_ready(void)
{
    return !(uart[UART_FLAGS / 4] & UART_RX_EMPTY);
}

char arch_uart_getc(void)
{
    return (char)uart[UART_DATA / 4];
}

enum { RTC_DATA = 0x00, RTC_LOAD = 0x08 };
static volatile uint32_t *const rtc = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_RTC_BASE);

int arch_rtc_read_ns(uint64_t *value)
{
    if (!value) return 1;
    *value = (uint64_t)rtc[RTC_DATA / 4] * UINT64_C(1000000000);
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
    uint64_t seconds = ns / UINT64_C(1000000000);
    if (seconds > UINT32_MAX) return 1;
    rtc[RTC_LOAD / 4] = (uint32_t)seconds;
    return ARCH_RTC_STATUS_OK;
}

enum {
    GICD_CONTROL = 0x000, GICD_TYPE = 0x004, GICD_ENABLE_SET = 0x100, GICD_ENABLE_CLEAR = 0x180,
    GICD_PENDING_CLEAR = 0x280, GICD_PRIORITY = 0x400, GICD_TARGETS = 0x800,
    GICD_CONFIGURATION = 0xc00,
    GICC_CONTROL = 0x00, GICC_PRIORITY_MASK = 0x04,
    GICC_ACKNOWLEDGE = 0x0c, GICC_END = 0x10, GICC_RUNNING_PRIORITY = 0x14,
    PHYSICAL_TIMER_IRQ = 30, GIC_SPURIOUS_FIRST = 1020,
};

static volatile uint32_t *const distributor = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_GIC_DIST_BASE);
static volatile uint32_t *const cpu_interface = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_GIC_CPU_BASE);
static unsigned timer_interrupts;
static int timer_ready;
static uint64_t tick_period, tick_deadline, programmed_deadline;
static struct virtio_irq_binding {
    void (*handler)(void *);
    void *owner;
} virtio_irqs[AARCH64_VIRT_VIRTIO_SLOTS];

#if defined(BOAROS_AARCH64_SCHEDULER)
void aarch64_dispatch_timer(uint64_t now, uint64_t elapsed, int from_user);
void aarch64_dispatch_device_irq(void);
#endif

int arch_external_interrupt_active(void)
{
    return timer_ready && (cpu_interface[GICC_RUNNING_PRIORITY / 4] & 0xffU) != 0xffU;
}

void aarch64_virt_irq_init(void)
{
    const uint32_t timer_bit = UINT32_C(1) << PHYSICAL_TIMER_IRQ;
    __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
    cpu_interface[GICC_CONTROL / 4] = 0;
    distributor[GICD_CONTROL / 4] = 0;
    distributor[GICD_ENABLE_CLEAR / 4] = timer_bit;
    distributor[GICD_PENDING_CLEAR / 4] = timer_bit;
    ((volatile uint8_t *)distributor)[GICD_PRIORITY + PHYSICAL_TIMER_IRQ] = 0x80;
    cpu_interface[GICC_PRIORITY_MASK / 4] = 0xff;
    distributor[GICD_ENABLE_SET / 4] = timer_bit;
    distributor[GICD_CONTROL / 4] = 1;
    cpu_interface[GICC_CONTROL / 4] = 1;
    __asm__ volatile("dsb sy\n\tisb" ::: "memory");
    timer_ready = 1;
}

int aarch64_virt_register_virtio_irq(uint32_t source, void (*handler)(void *), void *owner)
{
    const unsigned slot = source - AARCH64_VIRT_VIRTIO_IRQ_BASE;
    if (!timer_ready || !handler || !owner || slot >= AARCH64_VIRT_VIRTIO_SLOTS) return 0;
    unsigned implemented = ((distributor[GICD_TYPE / 4] & 31U) + 1) * 32;
    if (source >= implemented) return 0;
    KERNEL_IRQ_SCOPE(irq);
    if (virtio_irqs[slot].handler) return 0;
    uint32_t bit = UINT32_C(1) << (source % 32);
    distributor[GICD_ENABLE_CLEAR / 4 + source / 32] = bit;
    distributor[GICD_PENDING_CLEAR / 4 + source / 32] = bit;
    volatile uint8_t *bytes = (volatile uint8_t *)distributor;
    bytes[GICD_PRIORITY + source] = 0x80;
    bytes[GICD_TARGETS + source] = bytes[GICD_TARGETS]; /* This single CPU's target mask. */
    unsigned shift = 2 * (source % 16);
    unsigned config = GICD_CONFIGURATION / 4 + source / 16;
    /* The QEMU virt transports declare rising-edge SPIs. */
    distributor[config] = (distributor[config] & ~(3U << shift)) | (2U << shift);
    virtio_irqs[slot] = (struct virtio_irq_binding){handler, owner};
    __asm__ volatile("dsb sy" ::: "memory");
    distributor[GICD_ENABLE_SET / 4 + source / 32] = bit;
    __asm__ volatile("dsb sy" ::: "memory");
    return 1;
}

void aarch64_virt_unregister_virtio_irq(uint32_t source, void *owner)
{
    const unsigned slot = source - AARCH64_VIRT_VIRTIO_IRQ_BASE;
    KERNEL_IRQ_SCOPE(irq);
    if (slot >= AARCH64_VIRT_VIRTIO_SLOTS || !owner || virtio_irqs[slot].owner != owner)
        __builtin_trap();
    uint32_t bit = UINT32_C(1) << (source % 32);
    distributor[GICD_ENABLE_CLEAR / 4 + source / 32] = bit;
    distributor[GICD_PENDING_CLEAR / 4 + source / 32] = bit;
    __asm__ volatile("dsb sy" ::: "memory");
    virtio_irqs[slot] = (struct virtio_irq_binding){0};
}

static int deadline_reached(uint64_t now, uint64_t deadline)
{
    return deadline && (int64_t)(now - deadline) >= 0;
}

static void program_next_timer(uint64_t scheduler_deadline)
{
    uint64_t next = tick_deadline;
    if (scheduler_deadline && (!next || (int64_t)(scheduler_deadline - next) < 0))
        next = scheduler_deadline;
    if (next == programmed_deadline) return;
    if (next) {
        __asm__ volatile("msr cntp_cval_el0, %0\n\tmsr cntp_ctl_el0, %1\n\tisb"
                         :: "r"(next), "r"(UINT64_C(1)) : "memory");
    } else {
        __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
    }
    programmed_deadline = next;
}

void aarch64_virt_handle_irq(int from_user)
{
    uint32_t acknowledged = cpu_interface[GICC_ACKNOWLEDGE / 4];
    uint32_t source = acknowledged & 0x3ffU;
    if (source >= GIC_SPURIOUS_FIRST) return;
    uint64_t now = 0, elapsed = 0;
    int scheduler_due = 0;
    const unsigned slot = source - AARCH64_VIRT_VIRTIO_IRQ_BASE;
    int device_handled = slot < AARCH64_VIRT_VIRTIO_SLOTS && virtio_irqs[slot].handler;
    if (source == PHYSICAL_TIMER_IRQ) {
        struct kernel_cpu *cpu = kernel_cpu_current();
        now = arch_time_read_ordered();
        if (deadline_reached(now, tick_deadline)) {
            elapsed = 1 + (now - tick_deadline) / tick_period;
            tick_deadline += elapsed * tick_period;
        }
        scheduler_due = deadline_reached(now, cpu->timer_deadline);
        if (scheduler_due) cpu->timer_deadline = 0;
        /* Lower the level-triggered source before completing the GIC interrupt. */
        program_next_timer(cpu->timer_deadline);
        __atomic_fetch_add(&timer_interrupts, 1U, __ATOMIC_RELAXED);
        kernel_cpu_interrupt_handled();
    } else if (device_handled) {
        kernel_cpu_interrupt_handled();
        virtio_irqs[slot].handler(virtio_irqs[slot].owner);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    cpu_interface[GICC_END / 4] = acknowledged;
#if defined(BOAROS_AARCH64_SCHEDULER)
    if (tick_period && (elapsed || scheduler_due)) {
        /* The run queue may select a different stack. Finish the GIC first. */
        __asm__ volatile("dsb sy" ::: "memory");
        aarch64_dispatch_timer(now, elapsed, from_user);
    } else if (tick_period && device_handled) {
        __asm__ volatile("dsb sy" ::: "memory");
        aarch64_dispatch_device_irq();
    }
#else
    (void)from_user;
#endif
}

enum arch_timer_status arch_timer_set_scheduler_deadline(uint64_t deadline)
{
    if (!timer_ready) return ARCH_TIMER_STATUS_NOT_STARTED;
    KERNEL_IRQ_SCOPE(irq);
    kernel_cpu_current()->timer_deadline = deadline;
    program_next_timer(deadline);
    return ARCH_TIMER_STATUS_OK;
}

enum arch_timer_status aarch64_timer_start(uint32_t frequency, uint32_t ticks_per_second)
{
    if (!ticks_per_second || frequency < ticks_per_second) return ARCH_TIMER_STATUS_INVALID_FREQUENCY;
    KERNEL_IRQ_SCOPE(irq);
    if (!timer_ready) return ARCH_TIMER_STATUS_NOT_STARTED;
    if (tick_period) return ARCH_TIMER_STATUS_ALREADY_STARTED;
    tick_period = frequency / ticks_per_second;
    tick_deadline = arch_time_read_ordered() + tick_period;
    program_next_timer(kernel_cpu_current()->timer_deadline);
    return ARCH_TIMER_STATUS_OK;
}

int aarch64_virt_timer_check(uint64_t frequency)
{
    unsigned before = __atomic_load_n(&timer_interrupts, __ATOMIC_RELAXED);
    uint64_t start = arch_time_read_ordered();
    uint64_t deadline = start + frequency / 1000U;
    if (arch_timer_set_scheduler_deadline(deadline)) return 0;
    uintptr_t irq = arch_interrupt_save();
    arch_interrupt_restore(irq | ARCH_INTERRUPT_ENABLE_MASK);

    while (__atomic_load_n(&timer_interrupts, __ATOMIC_RELAXED) == before &&
           arch_time_read_ordered() - start < frequency / 10U) {}

    (void)arch_interrupt_save();
    (void)arch_timer_set_scheduler_deadline(0);
    arch_interrupt_restore(irq);
    return __atomic_load_n(&timer_interrupts, __ATOMIC_RELAXED) == before + 1;
}
