#include "char_device_internal.h"
#include <arch/context.h>
#include <arch/platform_io.h>
#include <arch/timer.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/rtc.h>
#include <kernel/time.h>
#include <kernel/wait_internal.h>

#define SECOND UINT64_C(1000000000)
#define DAY (86400 * SECOND)
#ifndef ARCH_RTC_MAX_SECONDS
#define ARCH_RTC_MAX_SECONDS (UINT64_MAX / SECOND)
#endif
#define RTC_AIE_ON 0x7001U
#define RTC_AIE_OFF 0x7002U
#define RTC_UIE_ON 0x7003U
#define RTC_UIE_OFF 0x7004U
#define RTC_ALM_SET 0x40247007U
#define RTC_ALM_READ 0x80247008U
#define RTC_RD_TIME 0x80247009U
#define RTC_SET_TIME 0x4024700aU
#define RTC_WKALM_SET 0x4028700fU
#define RTC_WKALM_RD 0x80287010U
#define RTC_IRQF 0x80U
#define RTC_AF 0x20U
#define RTC_UF 0x10U

struct rtc_time {
    int sec, min, hour, mday, mon, year, wday, yday, isdst;
};
struct rtc_alarm {
    uint8_t enabled, pending, padding[2];
    struct rtc_time time;
};

static struct kernel_raw_lock rtc_lock={
    .rank=KERNEL_RAW_RANK_OBJECT,.initialized=KERNEL_RAW_INITIALIZED
};
static struct kernel_wait_queue rtc_events=KERNEL_WAIT_QUEUE_STATIC_INITIALIZER;
static unsigned long pending_events;
static uint64_t alarm_time, update_time;
static unsigned opened, alarm_enabled, alarm_pending, hardware_alarm;
uint64_t kernel_rtc_next_tick;

static unsigned leap(unsigned year)
{ return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }
static const unsigned month_days[]={31,28,31,30,31,30,31,31,30,31,30,31};

static void date_from_ns(uint64_t ns,struct rtc_time *date)
{
    uint64_t seconds=ns/SECOND,days=seconds/86400;
    *date=(struct rtc_time){.sec=seconds%60,.min=seconds/60%60,
        .hour=seconds/3600%24,.wday=(days+4)%7};
    unsigned year=1970,month=0;
    while(days>=365+leap(year)) { days-=365+leap(year);year++; }
    date->year=year-1900;date->yday=days;
    while(days>=month_days[month]+(month==1 && leap(year))) {
        days-=month_days[month]+(month==1 && leap(year));month++;
    }
    date->mon=month;date->mday=days+1;
}
static int valid_clock(const struct rtc_time *date)
{
    return (unsigned)date->hour<24 && (unsigned)date->min<60 && (unsigned)date->sec<60;
}
static int date_to_ns(const struct rtc_time *date,uint64_t *ns)
{
    if(!valid_clock(date) || date->year<70 || date->year>654 || (unsigned)date->mon>=12)
        return -KERNEL_EINVAL;
    unsigned year=date->year+1900;
    if(date->mday<1 || (unsigned)date->mday>month_days[date->mon]+(date->mon==1 && leap(year)))
        return -KERNEL_EINVAL;
    uint64_t days=date->mday-1;
    for(unsigned y=1970;y<year;y++)days+=365+leap(y);
    for(int m=0;m<date->mon;m++)days+=month_days[m]+(m==1 && leap(year));
    uint64_t seconds=days*86400+date->hour*3600+date->min*60+date->sec;
    if(seconds>ARCH_RTC_MAX_SECONDS)return -KERNEL_ERANGE;
    *ns=seconds*SECOND;
    return 0;
}

static uint64_t next_second(uint64_t now)
{
    uint64_t next=now/SECOND+1;
    return next<=ARCH_RTC_MAX_SECONDS ? next*SECOND : 0;
}

static int program_locked(uint64_t now)
{
    uint64_t when=alarm_enabled ? (alarm_time ? alarm_time : 1) : 0;
    if(update_time && (!when || update_time<when))when=update_time;
#if !defined(BOAROS_ARCH_LOONGARCH)
    if(hardware_alarm) {
        if(arch_rtc_arm_alarm(when))when=0;
        else if(arch_rtc_read_ns(&now)!=ARCH_RTC_STATUS_OK)when=0;
    }
#endif
    uint64_t tick=0;
    if(when) {
        uint64_t delay=when>now ? when-now : 0;
        uint64_t raw=kernel_time_raw_ns();
        uint64_t target=delay>UINT64_MAX-raw ? UINT64_MAX : raw+delay;
        if(kernel_time_deadline_from_raw(target,&tick)!=KERNEL_TIME_STATUS_OK)
            tick=arch_time_read()+1;
    }
    if(__atomic_load_n(&kernel_rtc_next_tick,__ATOMIC_RELAXED)==tick)return 0;
    __atomic_store_n(&kernel_rtc_next_tick,tick,__ATOMIC_RELEASE);
    return 1;
}

static int rtc_deliver(uint64_t tick)
{
    struct kernel_wait_cursor cursor={0};
    int rearm;
    {
        KERNEL_RAW_SCOPE(guard,&rtc_lock);
        if(tick) {
            uint64_t next=__atomic_load_n(&kernel_rtc_next_tick,__ATOMIC_RELAXED);
            if(!next || (int64_t)(tick-next)<0)return 0;
        }
        uint64_t now;
        if(arch_rtc_read_ns(&now)!=ARCH_RTC_STATUS_OK) {
            alarm_enabled=0;update_time=0;
            return program_locked(0);
        }
        unsigned types=0;
        uint64_t count=0;
        if(alarm_enabled && now>=alarm_time) {
            alarm_enabled=0;alarm_pending=1;
            types|=RTC_AF;count=1;
        }
        if(update_time && now>=update_time) {
            types|=RTC_UF;
            uint64_t updates=(now-update_time)/SECOND+1;
            if(updates>count)count=updates;
            update_time=next_second(now);
        }
        rearm=program_locked(now);
        if(types) {
            unsigned long old_count=pending_events>>8;
            if(count>(~0UL>>8)-old_count)count=(~0UL>>8)-old_count;
            pending_events+=count<<8;
            pending_events|=RTC_IRQF|types;
            kernel_wait_cursor_prepare(&rtc_events,&cursor);
        }
    }
    if(cursor.queue)kernel_wait_cursor_wake(&cursor,1);
    return rearm;
}

void kernel_rtc_expire(uint64_t tick) { (void)rtc_deliver(tick); }
#if !defined(BOAROS_ARCH_LOONGARCH)
static void rtc_interrupt(void *owner)
{
    (void)owner;
    if(rtc_deliver(0))kernel_rtc_rearm_timer();
}
#endif
void kernel_rtc_attach(void)
{
#if !defined(BOAROS_ARCH_LOONGARCH)
    hardware_alarm=arch_rtc_register_alarm(rtc_interrupt,&rtc_events);
#endif
}

void kernel_rtc_shutdown(void)
{
    int rearm;
    {
        KERNEL_RAW_SCOPE(guard,&rtc_lock);
        alarm_enabled=alarm_pending=0;
        update_time=0;
        pending_events=0;
        rearm=program_locked(0);
        hardware_alarm=0;
    }
    if(rearm)kernel_rtc_rearm_timer();
}

static int rtc_open(struct kernel_heap *heap,struct kernel_task *caller,
    uint32_t flags,const struct kernel_vfs_file *path,void **instance)
{
    (void)heap;(void)caller;(void)flags;(void)path;(void)instance;
    KERNEL_RAW_SCOPE(guard,&rtc_lock);
    if(opened)return -KERNEL_EBUSY;
    uint64_t now;
    if(arch_rtc_read_ns(&now)!=ARCH_RTC_STATUS_OK)return -KERNEL_ENODEV;
    opened=1;pending_events=0;
    return 0;
}

static void rtc_release(void *instance)
{
    (void)instance;
    int rearm;
    {
        KERNEL_RAW_SCOPE(guard,&rtc_lock);
        opened=0;
        if(!update_time)return;
        update_time=0;
        uint64_t now;
        if(arch_rtc_read_ns(&now)!=ARCH_RTC_STATUS_OK) { alarm_enabled=0;now=0; }
        rearm=program_locked(now);
    }
    if(rearm)kernel_rtc_rearm_timer();
}

static int import(struct kernel_mm *mm,uint64_t user,void *out,size_t size)
{
    size_t count=0;
    return kernel_copy_from_user(mm,out,user,size,&count) || count!=size ? -KERNEL_EFAULT : 0;
}

static int export(struct kernel_mm *mm,uint64_t user,const void *data,size_t size)
{
    size_t count=0;
    return kernel_copy_to_user(mm,user,data,size,&count) || count!=size ? -KERNEL_EFAULT : 0;
}

static int rtc_ioctl(void *instance,struct kernel_task *caller,struct kernel_files *files,
    struct kernel_open_file_description **owner,struct kernel_mm *mm,uint64_t command,uint64_t argument)
{
    (void)instance;(void)caller;(void)files;(void)owner;
    struct rtc_alarm arg={0};
    uint64_t input=0,now=0;
    int error=0,rearm;
    switch(command) {
    case RTC_SET_TIME:
        if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_SYS_TIME))
            return -KERNEL_EACCES;
        error=import(mm,argument,&arg.time,sizeof(arg.time));
        if(!error)error=date_to_ns(&arg.time,&input);
        break;
    case RTC_WKALM_SET:
        error=import(mm,argument,&arg,sizeof(arg));
        if(!error)error=date_to_ns(&arg.time,&input);
        break;
    case RTC_ALM_SET:
        error=import(mm,argument,&arg.time,sizeof(arg.time));
        if(!error && !valid_clock(&arg.time))error=-KERNEL_EINVAL;
        break;
    case RTC_RD_TIME:case RTC_WKALM_RD:case RTC_ALM_READ:
    case RTC_AIE_ON:case RTC_AIE_OFF:case RTC_UIE_ON:case RTC_UIE_OFF:
        break;
    case 0x4004700c:case 0x4008700c:case 0x4004700e:case 0x4008700e:
    case 0x7005:case 0x7006:case 0x700f:case 0x7010:
    case 0x8008700b:case 0x8008700d:
        return -KERNEL_ENOTSUP;
    default:
        return -KERNEL_ENOTTY;
    }
    if(error)return error;
    {
        KERNEL_RAW_SCOPE(guard,&rtc_lock);
        if(command!=RTC_WKALM_RD && command!=RTC_ALM_READ &&
           arch_rtc_read_ns(&now)!=ARCH_RTC_STATUS_OK)return -KERNEL_ENODEV;
        switch(command) {
        case RTC_RD_TIME:
            kernel_raw_lock_release(&guard);
            date_from_ns(now,&arg.time);
            return export(mm,argument,&arg.time,sizeof(arg.time));
        case RTC_WKALM_RD:case RTC_ALM_READ:
            input=alarm_time;arg.enabled=alarm_enabled;arg.pending=alarm_pending;
            kernel_raw_lock_release(&guard);
            date_from_ns(input,&arg.time);
            return command==RTC_WKALM_RD ? export(mm,argument,&arg,sizeof(arg)) :
                export(mm,argument,&arg.time,sizeof(arg.time));
        case RTC_SET_TIME:
            if(arch_rtc_set_time(input,arg.time.year+1900,arg.time.mon+1,
                arg.time.mday,arg.time.hour,arg.time.min,arg.time.sec))return -KERNEL_EIO;
            now=input;
            if(update_time)update_time=next_second(now);
            break;
        case RTC_ALM_SET: {
            uint64_t start=now-now%DAY;
            uint64_t offset=(arg.time.hour*3600+arg.time.min*60+arg.time.sec)*SECOND;
            if(offset<(now%DAY)/SECOND*SECOND)offset+=DAY;
            if(offset>ARCH_RTC_MAX_SECONDS*SECOND-start)return -KERNEL_ERANGE;
            input=start+offset;
        }
            /* fall through */
        case RTC_WKALM_SET:
            alarm_time=input;alarm_enabled=!!arg.enabled;alarm_pending=0;
            break;
        case RTC_AIE_ON:
            if(alarm_enabled)return 0;
            alarm_enabled=1;alarm_pending=0;
            break;
        case RTC_AIE_OFF:alarm_enabled=0;break;
        case RTC_UIE_ON:
            if(update_time)return 0;
            update_time=next_second(now);
            break;
        case RTC_UIE_OFF:update_time=0;break;
        }
        rearm=program_locked(now);
    }
    if(rearm)kernel_rtc_rearm_timer();
    return 0;
}

static int rtc_read(void *instance,struct kernel_task *caller,uint32_t flags,
    void *buffer,size_t size,size_t *bytes)
{
    (void)instance;(void)caller;*bytes=0;
    if(size!=sizeof(unsigned int) && size<sizeof(unsigned long))return -KERNEL_EINVAL;
    for(;;) {
        struct kernel_wait_token token;
        {
            KERNEL_RAW_SCOPE(guard,&rtc_lock);
            if(pending_events) {
                unsigned long value=pending_events;
                pending_events=0;
                if(size==sizeof(unsigned int)) {
                    unsigned int narrow=value;
                    __builtin_memcpy(buffer,&narrow,sizeof(narrow));
                    *bytes=sizeof(narrow);
                } else {
                    __builtin_memcpy(buffer,&value,sizeof(value));
                    *bytes=sizeof(value);
                }
                return 0;
            }
            if(flags&KERNEL_FILES_O_NONBLOCK)return -KERNEL_EAGAIN;
            if(kernel_wait_prepare(&rtc_events,0,KERNEL_WAIT_INTERRUPTIBLE,&token))
                return -KERNEL_ERESTARTSYS;
        }
        enum kernel_wait_wake_reason reason=KERNEL_WAIT_SIGNALLED;
        int error=kernel_wait_park(&token,&reason);
        kernel_wait_finish(&token);
        if(error || reason==KERNEL_WAIT_SIGNALLED)return -KERNEL_ERESTARTSYS;
    }
}

static uint32_t rtc_poll(void *instance,uint32_t flags,uint32_t requested,
    struct kernel_wait_queue **queue)
{
    (void)instance;(void)flags;
    if(queue)*queue=&rtc_events;
    KERNEL_RAW_SCOPE(guard,&rtc_lock);
    return pending_events ? requested&(KERNEL_POLLIN|KERNEL_POLLRDNORM) : 0;
}

const struct kernel_char_device kernel_rtc_device={
    .rdev=0xa87,.kind=KERNEL_OPEN_FILE_KIND_RTC,.read_once=1,.stateless_io=1,
    .open=rtc_open,.release=rtc_release,.ioctl=rtc_ioctl,.read=rtc_read,.poll=rtc_poll,
};
