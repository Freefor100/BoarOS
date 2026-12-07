#ifndef BOAROS_PLATFORM_AARCH64_VIRT_H
#define BOAROS_PLATFORM_AARCH64_VIRT_H

#include <stdint.h>

struct kernel_heap;
struct dtb_boot_info;
struct dtb_arm_gic;
struct physical_page_allocator;
struct arch_trap_frame;

#define AARCH64_VIRT_UART_BASE 0x09000000UL
#define AARCH64_VIRT_RTC_BASE  0x09010000UL
#define AARCH64_VIRT_VIRTIO_BASE 0x0a000000UL
#define AARCH64_VIRT_VIRTIO_STRIDE 0x200UL
#define AARCH64_VIRT_VIRTIO_SLOTS 32U
#define AARCH64_VIRT_VIRTIO_IRQ_BASE 48U
#define AARCH64_VIRT_UART_IRQ 33U
#define AARCH64_VIRT_RTC_IRQ 34U

void aarch64_virt_console_init(void);
void aarch64_virt_puts(const char *message);
int aarch64_virt_irq_init(const struct dtb_arm_gic *);
#if BOAROS_MAX_CPUS > 1
int aarch64_virt_local_irq_init(void);
void aarch64_virt_local_irq_stop(void);
unsigned aarch64_virt_local_timer_interrupts(void);
enum aarch64_virt_sgi { AARCH64_SGI_SCHEDULER = 1, AARCH64_SGI_CONTEXT_SYNC = 2 };
unsigned aarch64_virt_send_ipis(unsigned targets, enum aarch64_virt_sgi);
#endif
void aarch64_virt_handle_irq(const struct arch_trap_frame *user_frame, uint64_t pc);
volatile uint32_t *aarch64_virt_redistributor(unsigned logical);
int aarch64_virt_register_spi(uint32_t source, int edge, void (*handler)(void *), void *owner);
void aarch64_virt_unregister_spi(uint32_t source, void *owner);
int aarch64_virt_tty_start(struct kernel_heap *heap, uint32_t frequency);
int aarch64_virt_tty_drain(void);
int aarch64_virt_tty_stop(void);
uint64_t aarch64_virt_rtc_stop(void);
int aarch64_virt_timer_check(uint64_t frequency);
int aarch64_virt_root_boot(const struct dtb_boot_info *, struct physical_page_allocator *,
                          uint32_t frequency, unsigned entry_level);

#endif
