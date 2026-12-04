#include <arch/context.h>
#include <arch/aarch64/mmu.h>
#include <arch/platform_io.h>
#include <arch/timer.h>
#include <kernel/console.h>
#include <kernel/cpu.h>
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
    GICD_CONTROL = 0x000, GICD_ENABLE_SET = 0x100, GICD_ENABLE_CLEAR = 0x180,
    GICD_PENDING_CLEAR = 0x280, GICD_PRIORITY = 0x400,
    GICC_CONTROL = 0x00, GICC_PRIORITY_MASK = 0x04,
    GICC_ACKNOWLEDGE = 0x0c, GICC_END = 0x10, GICC_RUNNING_PRIORITY = 0x14,
    PHYSICAL_TIMER_IRQ = 30, GIC_SPURIOUS_FIRST = 1020,
};

static volatile uint32_t *const distributor = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_GIC_DIST_BASE);
static volatile uint32_t *const cpu_interface = (volatile uint32_t *)(AARCH64_DIRECT_BASE | AARCH64_VIRT_GIC_CPU_BASE);
static unsigned timer_interrupts;
static int timer_ready;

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

void aarch64_virt_handle_irq(void)
{
    uint32_t acknowledged = cpu_interface[GICC_ACKNOWLEDGE / 4];
    uint32_t source = acknowledged & 0x3ffU;
    if (source >= GIC_SPURIOUS_FIRST) return;
    if (source == PHYSICAL_TIMER_IRQ) {
        __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
        __atomic_fetch_add(&timer_interrupts, 1U, __ATOMIC_RELAXED);
        kernel_cpu_interrupt_handled();
    }
    __asm__ volatile("dsb sy" ::: "memory");
    cpu_interface[GICC_END / 4] = acknowledged;
}

enum arch_timer_status arch_timer_set_scheduler_deadline(uint64_t deadline)
{
    if (!timer_ready) return ARCH_TIMER_STATUS_NOT_STARTED;
    if (deadline) {
        __asm__ volatile("msr cntp_cval_el0, %0\n\tmsr cntp_ctl_el0, %1\n\tisb"
                         :: "r"(deadline), "r"(UINT64_C(1)) : "memory");
    } else {
        __asm__ volatile("msr cntp_ctl_el0, xzr\n\tisb" ::: "memory");
    }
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
