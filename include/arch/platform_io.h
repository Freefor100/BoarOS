#ifndef BOAROS_ARCH_PLATFORM_IO_H
#define BOAROS_ARCH_PLATFORM_IO_H
#include <stdint.h>
#if defined(BOAROS_ARCH_LOONGARCH) || defined(BOAROS_ARCH_AARCH64)
unsigned arch_uart_rx_ready(void);
char arch_uart_getc(void);
int arch_external_interrupt_active(void);
int arch_rtc_read_ns(uint64_t *);
int arch_rtc_set_time(uint64_t ns,unsigned year,unsigned month,unsigned day,
    unsigned hour,unsigned minute,unsigned second);
#define ARCH_RTC_STATUS_OK 0
#if defined(BOAROS_ARCH_AARCH64)
#define ARCH_RTC_MAX_SECONDS UINT32_MAX
int arch_rtc_register_alarm(void (*handler)(void *), void *owner);
int arch_rtc_arm_alarm(uint64_t ns);
#endif
#else
#include <arch/riscv/virt_uart.h>
#include <arch/riscv/plic.h>
#include <arch/riscv/virt_rtc.h>
#define arch_uart_rx_ready virt_uart_rx_ready
#define arch_uart_getc virt_uart_getc
#define arch_external_interrupt_active riscv_plic_in_interrupt
#define arch_rtc_read_ns riscv_virt_rtc_read_device_ns
#define arch_rtc_set_time riscv_virt_rtc_set_time
#define arch_rtc_register_alarm riscv_virt_rtc_register_alarm
#define arch_rtc_arm_alarm riscv_virt_rtc_arm_alarm
#define ARCH_RTC_STATUS_OK RISCV_VIRT_RTC_STATUS_OK
#endif
#endif
