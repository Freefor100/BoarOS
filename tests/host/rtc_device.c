#include "../../fs/char_device_internal.h"
#include <arch/riscv/virt_rtc.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/rtc.h>
#include <kernel/time.h>
#include <kernel/wait_internal.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>

static uint64_t clock_ns;
static uint64_t hardware_deadline;
static int missing,fault,privileged;
static struct kernel_credentials credentials;
static void (*alarm_handler)(void *);
static void *alarm_owner;

enum riscv_virt_rtc_status riscv_virt_rtc_read_ns(uint64_t *p)
{
    *p=clock_ns;
    return missing?RISCV_VIRT_RTC_STATUS_UNAVAILABLE:RISCV_VIRT_RTC_STATUS_OK;
}
int riscv_virt_rtc_read_device_ns(uint64_t *p) { return riscv_virt_rtc_read_ns(p); }
int riscv_virt_rtc_set_time(uint64_t ns,unsigned year,unsigned month,unsigned day,
    unsigned hour,unsigned minute,unsigned second)
{
    (void)year;(void)month;(void)day;(void)hour;(void)minute;(void)second;
    clock_ns=ns;
    return 0;
}
int riscv_virt_rtc_register_alarm(void (*handler)(void *),void *owner)
{ alarm_handler=handler;alarm_owner=owner;return 1; }
int riscv_virt_rtc_arm_alarm(uint64_t ns)
{
    assert(alarm_handler);
    hardware_deadline=0;
    if(ns && ns<=clock_ns)return 0;
    hardware_deadline=ns;
    return 1;
}

void kernel_raw_lock_acquire(struct kernel_raw_lock *lock,struct kernel_raw_guard *guard)
{ assert(!lock->word);lock->word=1;guard->lock=lock; }
void kernel_raw_lock_release(struct kernel_raw_guard *guard)
{ assert(guard->lock->word);guard->lock->word=0;guard->lock=0; }
const struct kernel_credentials *kernel_credentials_current(void) { return &credentials; }
int kernel_credentials_capable(const struct kernel_credentials *c,unsigned capability)
{ assert(c==&credentials && capability==KERNEL_CAP_SYS_TIME);return privileged; }

uint64_t kernel_time_raw_ns(void) { return clock_ns; }
uint64_t riscv_time_read(void) { return clock_ns; }
enum kernel_time_status kernel_time_deadline_from_raw(uint64_t ns,uint64_t *tick)
{ *tick=ns;return KERNEL_TIME_STATUS_OK; }
void kernel_rtc_rearm_timer(void) {}
int kernel_wait_cursor_prepare(struct kernel_wait_queue *q,struct kernel_wait_cursor *c)
{ (void)q;(void)c;return 0; }
void kernel_wait_cursor_wake(struct kernel_wait_cursor *c,int all)
{ (void)c;(void)all;assert(0); }
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *q,uint64_t t,int i,struct kernel_wait_token *w)
{ (void)q;(void)t;(void)i;(void)w;assert(0); }
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *w)
{ (void)w;assert(0); }
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *w,enum kernel_wait_wake_reason *r)
{ (void)w;(void)r;assert(0); }

enum kernel_uaccess_status kernel_copy_to_user(struct kernel_mm *mm,uint64_t address,
    const void *data,size_t size,size_t *copied)
{
    (void)mm;
    if(fault){*copied=0;return KERNEL_UACCESS_STATUS_FAULT;}
    memcpy((void *)(uintptr_t)address,data,size);*copied=size;return KERNEL_UACCESS_STATUS_OK;
}
enum kernel_uaccess_status kernel_copy_from_user(struct kernel_mm *mm,void *data,uint64_t address,
    size_t size,size_t *copied)
{
    (void)mm;
    if(fault){*copied=0;return KERNEL_UACCESS_STATUS_FAULT;}
    memcpy(data,(void *)(uintptr_t)address,size);*copied=size;return KERNEL_UACCESS_STATUS_OK;
}

static int control(uint32_t cmd,void *arg)
{ return kernel_rtc_device.ioctl(0,0,0,0,0,cmd,(uintptr_t)arg); }

int main(void)
{
    int t[9];
    missing=1;assert(kernel_rtc_device.open(0,0,0,0,0)==-KERNEL_ENODEV);
    missing=0;
    assert(!kernel_rtc_device.open(0,0,0,0,0));
    assert(kernel_rtc_device.open(0,0,0,0,0)==-KERNEL_EBUSY);
    assert(!control(0x80247009,t) && t[3]==1 && t[4]==0 && t[5]==70);
    clock_ns=1709251199ULL*1000000000;
    assert(!control(0x80247009,t));
    assert(t[0]==59 && t[1]==59 && t[2]==23 && t[3]==29 && t[4]==1 && t[5]==124 && t[6]==4 && t[7]==59 && !t[8]);
    clock_ns=4107542400ULL*1000000000;
    assert(!control(0x80247009,t));
    assert(t[3]==1 && t[4]==2 && t[5]==200 && t[7]==59);
    assert(control(0x4024700a,t)==-KERNEL_EACCES);
    privileged=1;fault=1;
    assert(control(0x80247009,t)==-KERNEL_EFAULT);
    assert(control(0x4024700a,t)==-KERNEL_EFAULT);
    fault=0;t[4]=12;
    assert(control(0x4024700a,t)==-KERNEL_EINVAL);
    t[4]=2;t[2]=12;
    assert(!control(0x4024700a,t) && clock_ns==4107585600ULL*1000000000);
    assert(control(0xffff,0)==-KERNEL_ENOTTY);

    unsigned long event;
    size_t count;
    assert(kernel_rtc_device.read(0,0,KERNEL_FILES_O_NONBLOCK,&event,sizeof(event),&count)==-KERNEL_EAGAIN);
    assert(!control(0x7003,0) && kernel_rtc_next_tick==clock_ns+1000000000);
    clock_ns+=3000000000ULL;
    kernel_rtc_expire(clock_ns);
    assert(kernel_rtc_device.poll(0,0,KERNEL_POLLIN,0)==KERNEL_POLLIN);
    assert(!kernel_rtc_device.read(0,0,KERNEL_FILES_O_NONBLOCK,&event,sizeof(event),&count));
    assert(event==(3<<8|0x90) && count==sizeof(event));
    t[0]=5;
    assert(!control(0x40247007,t) && !control(0x7001,0));
    kernel_rtc_device.release(0);
    assert(kernel_rtc_next_tick==clock_ns+2000000000);
    clock_ns+=2000000000;
    kernel_rtc_expire(clock_ns);
    assert(!kernel_rtc_next_tick && !kernel_rtc_device.open(0,0,0,0,0));
    assert(kernel_rtc_device.read(0,0,KERNEL_FILES_O_NONBLOCK,&event,sizeof(event),&count)==-KERNEL_EAGAIN);
    assert(!control(0x7001,0));
    kernel_rtc_expire(kernel_rtc_next_tick);
    unsigned int narrow;
    assert(!kernel_rtc_device.read(0,0,KERNEL_FILES_O_NONBLOCK,&narrow,sizeof(narrow),&count));
    assert(narrow==(1<<8|0xa0) && count==sizeof(narrow));
    kernel_rtc_device.release(0);

    kernel_rtc_attach();
    assert(!kernel_rtc_device.open(0,0,0,0,0));
    assert(!control(0x7003,0));
    assert(!kernel_rtc_next_tick && hardware_deadline==clock_ns+1000000000);
    clock_ns=hardware_deadline;
    alarm_handler(alarm_owner);
    assert(!kernel_rtc_device.read(0,0,KERNEL_FILES_O_NONBLOCK,&event,sizeof(event),&count));
    assert(event==(1<<8|0x90) && hardware_deadline==clock_ns+1000000000);

    assert(!control(0x80247009,t));
    assert(!control(0x40247007,t) && !control(0x7001,0));
    assert(!hardware_deadline && kernel_rtc_next_tick==clock_ns);
    kernel_rtc_expire(clock_ns);
    assert(!kernel_rtc_device.read(0,0,KERNEL_FILES_O_NONBLOCK,&event,sizeof(event),&count));
    assert(event==(1<<8|0xa0) && !kernel_rtc_next_tick && hardware_deadline==clock_ns+1000000000);

    kernel_rtc_device.release(0);
    kernel_rtc_shutdown();
    assert(!hardware_deadline && !kernel_rtc_next_tick);
    puts("PASS RTC epoch, permissions, events, hardware-to-timer handoff and shutdown");
}
