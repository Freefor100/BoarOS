#ifndef BOAROS_ARCH_AARCH64_TIMER_H
#define BOAROS_ARCH_AARCH64_TIMER_H

#include <stdint.h>

enum arch_timer_status { ARCH_TIMER_STATUS_OK, ARCH_TIMER_STATUS_NOT_STARTED };

static inline uint64_t arch_time_read(void)
{
    uint64_t value;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(value));
    return value;
}

static inline uint64_t arch_time_read_ordered(void)
{
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(value) :: "memory");
    return value;
}

enum arch_timer_status arch_timer_set_scheduler_deadline(uint64_t deadline);

#endif
