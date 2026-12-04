#ifndef BOAROS_KERNEL_RTC_H
#define BOAROS_KERNEL_RTC_H

#include <stdint.h>

void kernel_rtc_attach(void);
void kernel_rtc_shutdown(void);
extern uint64_t kernel_rtc_next_tick;
void kernel_rtc_expire(uint64_t tick);
void kernel_rtc_rearm_timer(void);

#endif
