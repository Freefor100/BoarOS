#include <arch/riscv/virt_rtc.h>
#include <arch/riscv/plic.h>
#include <arch/bus.h>

#include <stdint.h>

/* Goldfish RTC registers: reading TIME_LOW latches TIME_HIGH. */
#define VIRT_RTC_TIME_LOW 0x00U
#define VIRT_RTC_TIME_HIGH 0x04U

/* Samples must be plausible wall clock: after 2020-01-01, within 1s apart. */
#define VIRT_RTC_MINIMUM_NS UINT64_C(1577836800000000000)
#define VIRT_RTC_MAXIMUM_DELTA_NS UINT64_C(1000000000)

static int rtc_present;

static uint64_t virt_rtc_sample(void)
{
    volatile uint32_t *base = (volatile uint32_t *)VIRT_RTC_MMIO_KERNEL_BASE;
    uint64_t time_low = base[VIRT_RTC_TIME_LOW / 4U];
    uint64_t time_high = base[VIRT_RTC_TIME_HIGH / 4U];

    return (time_high << 32) | time_low;
}

enum riscv_virt_rtc_status riscv_virt_rtc_read_ns(uint64_t *nanoseconds)
{
    uint64_t first;
    uint64_t second;

    if (nanoseconds == 0) {
        return RISCV_VIRT_RTC_STATUS_UNAVAILABLE;
    }

    first = virt_rtc_sample();
    second = virt_rtc_sample();
    if (first < VIRT_RTC_MINIMUM_NS || second < first ||
        second - first > VIRT_RTC_MAXIMUM_DELTA_NS) {
        return RISCV_VIRT_RTC_STATUS_UNAVAILABLE;
    }

    rtc_present = 1;
    *nanoseconds = second;
    return RISCV_VIRT_RTC_STATUS_OK;
}

int riscv_virt_rtc_read_device_ns(uint64_t *nanoseconds)
{
    if (!rtc_present) return RISCV_VIRT_RTC_STATUS_UNAVAILABLE;
    *nanoseconds=virt_rtc_sample();
    return RISCV_VIRT_RTC_STATUS_OK;
}

int riscv_virt_rtc_set_time(uint64_t ns,unsigned year,unsigned month,unsigned day,
    unsigned hour,unsigned minute,unsigned second)
{
    (void)year;(void)month;(void)day;(void)hour;(void)minute;(void)second;
    volatile uint32_t *base=(volatile uint32_t *)VIRT_RTC_MMIO_KERNEL_BASE;
    base[VIRT_RTC_TIME_HIGH/4]=(uint32_t)(ns>>32);
    base[VIRT_RTC_TIME_LOW/4]=(uint32_t)ns;
    arch_io_barrier();
    return 0;
}

int riscv_virt_rtc_register_alarm(void (*handler)(void *),void *owner)
{
    /* Interrupt 11 is the Goldfish RTC device on QEMU virt. */
    return rtc_present && riscv_plic_register(11,handler,owner);
}

int riscv_virt_rtc_arm_alarm(uint64_t ns)
{
    volatile uint32_t *base=(volatile uint32_t *)VIRT_RTC_MMIO_KERNEL_BASE;
    base[0x14/4]=1; /* Clear previous alarm and pending interrupt. */
    base[0x1c/4]=1;
    if(ns) {
        base[0x0c/4]=(uint32_t)(ns>>32);
        base[0x08/4]=(uint32_t)ns;
    }
    base[0x10/4]=!!ns;
    arch_io_barrier();
    return 1;
}
