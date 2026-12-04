#ifndef BOAROS_PLATFORM_AARCH64_VIRT_H
#define BOAROS_PLATFORM_AARCH64_VIRT_H

#include <stdint.h>

#define AARCH64_VIRT_GIC_DIST_BASE 0x08000000UL
#define AARCH64_VIRT_GIC_CPU_BASE  0x08010000UL
#define AARCH64_VIRT_UART_BASE 0x09000000UL
#define AARCH64_VIRT_RTC_BASE  0x09010000UL

void aarch64_virt_console_init(void);
void aarch64_virt_puts(const char *message);
void aarch64_virt_irq_init(void);
void aarch64_virt_handle_irq(int from_user);
int aarch64_virt_timer_check(uint64_t frequency);

#endif
