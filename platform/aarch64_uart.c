#include <arch/context.h>
#include <arch/platform_io.h>
#include <arch/aarch64/mmu.h>
#include <kernel/console.h>
#include <platform/aarch64_virt.h>

#ifdef BOAROS_AARCH64_ROOT
#include <arch/timer.h>
#include <kernel/errno.h>
#include <kernel/scheduler.h>
#include <kernel/tty.h>
#endif

enum {
    UART_DATA = 0x00, UART_FLAGS = 0x18, UART_DIVISOR_INT = 0x24,
    UART_DIVISOR_FRAC = 0x28, UART_LINE_CONTROL = 0x2c, UART_CONTROL = 0x30,
    UART_INTERRUPT_MASK = 0x38, UART_MASKED_STATUS = 0x40, UART_INTERRUPT_CLEAR = 0x44,
    UART_BUSY = 1U << 3, UART_RX_EMPTY = 1U << 4, UART_TX_FULL = 1U << 5,
    UART_8BIT = 3U << 5, UART_FIFO = 1U << 4, UART_ENABLE = 1U,
    UART_TX_ENABLE = 1U << 8, UART_RX_ENABLE = 1U << 9,
    UART_RX_IRQ = 1U << 4, UART_TX_IRQ = 1U << 5, UART_RX_TIMEOUT = 1U << 6,
    UART_INPUT_IRQS = UART_RX_IRQ | UART_RX_TIMEOUT,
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

#ifdef BOAROS_AARCH64_ROOT
#define UART_INPUT_SIZE 256U
static struct aarch64_uart_port {
    struct kernel_tty *tty;
    struct kernel_thread_join worker;
    struct kernel_wait_queue work;
    struct kernel_tty_rx input[UART_INPUT_SIZE];
    uint32_t read, write, frequency, generation;
    uint64_t stop_deadline;
    int receiver, active, transmitting;
} serial;

static void wake(void *owner)
{
    struct aarch64_uart_port *port = owner;
    uintptr_t irq = arch_interrupt_save();
    port->generation++;
    if (kernel_wait_queue_wake_all(&port->work)) __builtin_trap();
    arch_interrupt_restore(irq);
}

static uint32_t input_mask(const struct aarch64_uart_port *port)
{
    return port->active && port->receiver && !port->stop_deadline &&
        port->write - port->read < UART_INPUT_SIZE ? UART_INPUT_IRQS : 0;
}

static void serial_irq(void *owner)
{
    struct aarch64_uart_port *port = owner;
    uint32_t status = uart[UART_MASKED_STATUS / 4];
    if (status & UART_INPUT_IRQS) {
        for (unsigned i = 0; i < 32 && input_mask(port) && arch_uart_rx_ready(); ++i) {
            uint32_t data = uart[UART_DATA / 4];
            /* Map PL011 OE/BE/PE/FE to the line discipline's 8250 status bits. */
            uint8_t errors = ((data >> 10) & 2) | ((data >> 6) & 16) |
                             ((data >> 7) & 4) | ((data >> 5) & 8);
            port->input[port->write++ % UART_INPUT_SIZE] = (struct kernel_tty_rx){data, errors};
        }
        uart[UART_INTERRUPT_CLEAR / 4] = UART_RX_TIMEOUT;
    }
    /* The worker re-enables TX IRQs only when it runs out of FIFO space. */
    uart[UART_INTERRUPT_MASK / 4] = input_mask(port);
    wake(port);
}

static size_t transmit(void *owner, const unsigned char *bytes, size_t size)
{
    struct aarch64_uart_port *port = owner;
    size_t sent = 0;
    while (sent < size && !(uart[UART_FLAGS / 4] & UART_TX_FULL))
        uart[UART_DATA / 4] = bytes[sent++];
    if (sent) port->transmitting = 1;
    return sent;
}

static int drained(void *owner)
{
    (void)owner;
    return !(uart[UART_FLAGS / 4] & UART_BUSY);
}

static int configure(void *owner, struct kernel_tty_termios *settings)
{
    struct aarch64_uart_port *port = owner;
    /* The virtual console always uses 115200 baud, eight data bits and no parity. */
    const uint32_t line_mask = 0xd00f137f; /* Baud, framing and hardware flow control. */
    const uint32_t line = 0x1002 | 0x30; /* B115200 | CS8 */
    settings->cflag = (settings->cflag & ~line_mask) | line;
    port->receiver = (settings->cflag & 0x80) != 0;
    uart[UART_INTERRUPT_MASK / 4] = (uart[UART_INTERRUPT_MASK / 4] & UART_TX_IRQ) | input_mask(port);
    return 0;
}

static void serial_worker(void *owner)
{
    struct aarch64_uart_port *port = owner;
    for (;;) {
        struct kernel_tty_rx batch[32];
        unsigned count = 0;
        uintptr_t irq = arch_interrupt_save();
        /* A kick during TTY service must still be visible before we sleep. */
        const uint32_t generation = port->generation;
        while (!port->stop_deadline && count < 32 && port->read != port->write)
            batch[count++] = port->input[port->read++ % UART_INPUT_SIZE];
        arch_interrupt_restore(irq);
        if (count) kernel_tty_receive(port->tty, batch, count);
        size_t written = kernel_tty_service_output(port->tty, 64);

        irq = arch_interrupt_save();
        int pending = kernel_tty_output_pending(port->tty);
        int tx_full = (uart[UART_FLAGS / 4] & UART_TX_FULL) != 0;
        if (port->transmitting && drained(port)) {
            port->transmitting = 0;
            kernel_tty_transport_ready(port->tty);
        }
        if (port->stop_deadline && ((!pending && drained(port)) || arch_time_read() >= port->stop_deadline)) {
            arch_interrupt_restore(irq);
            return;
        }
        uart[UART_INTERRUPT_MASK / 4] = input_mask(port) | (pending && tx_full ? UART_TX_IRQ : 0);
        if (port->generation != generation || (!port->stop_deadline && port->read != port->write) ||
            (pending && !tx_full && written)) {
            if (kernel_scheduler_yield_current()) __builtin_trap();
        } else {
            uint64_t deadline = (port->transmitting || port->stop_deadline) ?
                arch_time_read() + port->frequency / 100 : 0;
            enum kernel_wait_wake_reason reason;
            if (KERNEL_WAIT_RECHECK(&port->work, deadline, 0, &reason, 1)) __builtin_trap();
        }
        arch_interrupt_restore(irq);
    }
}

int aarch64_virt_tty_start(struct kernel_heap *heap, uint32_t frequency)
{
    static const struct kernel_tty_transport transport = {
        .transmit = transmit, .drained = drained, .configure = configure, .kick = wake,
    };
    uintptr_t irq = arch_interrupt_save();
    serial.frequency = frequency;
    kernel_wait_queue_init(&serial.work);
    int error = kernel_tty_create(heap, &transport, &serial, &serial.tty);
    if (!error) {
        if (!aarch64_virt_register_spi(AARCH64_VIRT_UART_IRQ, 0, serial_irq, &serial))
            error = -KERNEL_EIO;
        else if (kernel_thread_create_joinable(serial_worker, &serial, &serial.worker)) {
            aarch64_virt_unregister_spi(AARCH64_VIRT_UART_IRQ, &serial);
            error = -KERNEL_ENOMEM;
        }
        if (error) {
            while (!drained(&serial)) {}
            if (kernel_tty_destroy(&serial.tty)) __builtin_trap();
        } else {
            kernel_tty_publish_serial(serial.tty);
            serial.active = 1;
            uart[UART_INTERRUPT_MASK / 4] = input_mask(&serial);
        }
    }
    arch_interrupt_restore(irq);
    return error;
}

int aarch64_virt_tty_drain(void)
{
    if (!serial.tty) return 0;
    uintptr_t irq = arch_interrupt_save();
    int first_shutdown = !serial.stop_deadline;
    serial.stop_deadline = arch_time_read() + serial.frequency;
    if (first_shutdown) kernel_tty_shutdown(serial.tty);
    uart[UART_INTERRUPT_MASK / 4] &= UART_TX_IRQ;
    if (serial.worker.task || kernel_tty_output_pending(serial.tty) || !drained(&serial)) {
        if (!serial.worker.task && kernel_thread_create_joinable(serial_worker, &serial, &serial.worker)) {
            arch_interrupt_restore(irq);
            return -KERNEL_ENOMEM;
        }
        wake(&serial);
        kernel_thread_join(&serial.worker);
    }
    uart[UART_INTERRUPT_MASK / 4] = 0;
    int error = kernel_tty_output_pending(serial.tty) || !drained(&serial) ? -KERNEL_EBUSY : 0;
    arch_interrupt_restore(irq);
    return error;
}

int aarch64_virt_tty_stop(void)
{
    int error = aarch64_virt_tty_drain();
    if (error || !serial.tty) return error;
    uintptr_t irq = arch_interrupt_save();
    error = kernel_tty_destroy(&serial.tty);
    if (!error) {
        aarch64_virt_unregister_spi(AARCH64_VIRT_UART_IRQ, &serial);
        serial.active = 0;
    }
    arch_interrupt_restore(irq);
    return error;
}
#endif
