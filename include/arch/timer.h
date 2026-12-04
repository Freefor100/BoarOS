#ifndef BOAROS_ARCH_TIMER_H
#define BOAROS_ARCH_TIMER_H
#if defined(BOAROS_ARCH_LOONGARCH)
#include <arch/loongarch/timer.h>
#elif defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/timer.h>
#else
#include <arch/riscv/timer.h>
#define arch_time_read riscv_time_read
#define arch_time_read_ordered riscv_time_read_ordered
#define arch_timer_status riscv_timer_status
#define arch_timer_set_scheduler_deadline riscv_timer_set_scheduler_deadline
#define ARCH_TIMER_STATUS_OK RISCV_TIMER_STATUS_OK
#define ARCH_TIMER_STATUS_NOT_STARTED RISCV_TIMER_STATUS_NOT_STARTED
#endif
#endif
