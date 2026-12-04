#ifndef BOAROS_PLATFORM_AARCH64_VIRT_H
#define BOAROS_PLATFORM_AARCH64_VIRT_H

#include <stdint.h>

#define AARCH64_VIRT_GIC_DIST_BASE 0x08000000UL
#define AARCH64_VIRT_GIC_CPU_BASE  0x08010000UL
#define AARCH64_VIRT_UART_BASE 0x09000000UL
#define AARCH64_VIRT_RTC_BASE  0x09010000UL
#define AARCH64_VIRT_VIRTIO_BASE 0x0a000000UL
#define AARCH64_VIRT_VIRTIO_STRIDE 0x200UL
#define AARCH64_VIRT_VIRTIO_SLOTS 32U
#define AARCH64_VIRT_VIRTIO_IRQ_BASE 48U

void aarch64_virt_console_init(void);
void aarch64_virt_puts(const char *message);
void aarch64_virt_irq_init(void);
void aarch64_virt_handle_irq(int from_user);
int aarch64_virt_register_virtio_irq(uint32_t source, void (*handler)(void *), void *owner);
void aarch64_virt_unregister_virtio_irq(uint32_t source, void *owner);
int aarch64_virt_timer_check(uint64_t frequency);

#endif
