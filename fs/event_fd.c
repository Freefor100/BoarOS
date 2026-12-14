#include <kernel/aio.h>
#include <kernel/credentials.h>
#include "open_file_internal.h"
#include <kernel/avl.h>
#include <stddef.h>
#include "files/private.h"
#include "uaccess_iov_internal.h"
#include <kernel/event_fd.h>
#include <kernel/heap.h>
#include <kernel/errno.h>
#include <kernel/rtc.h>
#include <kernel/raw_lock.h>
#include <kernel/wait_internal.h>
#include <kernel/signal.h>
#include <kernel/task.h>
#include <kernel/time.h>
#include <arch/timer.h>
#if BOAROS_MAX_CPUS > 1
#include <arch/smp.h>
#endif

#define EVENT_SEMAPHORE 1U
#define EVENT_NONBLOCK 04000U
#define EVENT_CLOEXEC 02000000U
struct kernel_event_fd {
    /* The OFD allocation owns this object; dup/fork share exactly this counter. */
    struct kernel_open_file_description file;
    struct kernel_raw_lock lock;
    struct kernel_wait_queue waiters;
    uint64_t count;
    uint32_t semaphore;
};
struct kernel_counter_fd {
    struct kernel_event_fd event;
    struct kernel_wait_queue readers,writers;
};
static struct kernel_event_fd *event_of(struct kernel_open_file_description *file)
{ return (struct kernel_event_fd *)file; }

struct kernel_timer_fd {
    struct kernel_event_fd event;
    struct kernel_avl_node deadline;
    struct kernel_timer_fd *cancel_next,**cancel_previous,*notify_next;
    uint64_t expires,interval,cancel_offset;
    uint32_t clock,flags,notifications;
    uint8_t indexed,expired,realtime,canceled;
};
static struct kernel_raw_lock timer_lock={.rank=KERNEL_RAW_RANK_OBJECT,.initialized=KERNEL_RAW_INITIALIZED};
static struct kernel_avl_node *timer_root;
static struct kernel_timer_fd *cancel_timers;
uint64_t kernel_timer_fd_next;
static int is_timer(const struct kernel_event_fd *event)
{ return event->file.kind==KERNEL_OPEN_FILE_KIND_TIMERFD; }
static struct kernel_raw_lock *event_lock(struct kernel_event_fd *event)
{ return is_timer(event)?&timer_lock:&event->lock; }
static uint64_t timer_now(const struct kernel_timer_fd *timer)
{ return timer->realtime?kernel_time_realtime_ns():kernel_time_monotonic_ns(); }
static void timer_cancel_registration(struct kernel_timer_fd *timer,int enable)
{
    if(enable&&!timer->cancel_previous) {
        timer->cancel_next=cancel_timers;timer->cancel_previous=&cancel_timers;
        if(cancel_timers)cancel_timers->cancel_previous=&timer->cancel_next;
        cancel_timers=timer;
    } else if(!enable&&timer->cancel_previous) {
        *timer->cancel_previous=timer->cancel_next;
        if(timer->cancel_next)timer->cancel_next->cancel_previous=timer->cancel_previous;
        timer->cancel_next=0;timer->cancel_previous=0;
    }
}
static int timer_canceled(struct kernel_timer_fd *timer)
{
    if(!timer->cancel_previous||!timer->canceled)return 0;
    timer->canceled=0;timer->cancel_offset=kernel_time_boot_realtime_offset();return 1;
}
static void timer_remove(struct kernel_timer_fd *timer)
{
    if (!timer->indexed) return;
    timer_root=kernel_avl_remove_node(timer_root,&timer->deadline);
    timer->deadline=(struct kernel_avl_node){0};timer->indexed=0;
}
static struct kernel_timer_fd *timer_first(void)
{
    struct kernel_avl_node *node=kernel_avl_first(timer_root);
    return node?(void *)((char *)node- offsetof(struct kernel_timer_fd,deadline)):0;
}
static void timer_publish(void)
{
    struct kernel_timer_fd *first=timer_first();
    uint64_t when=first?first->deadline.key:0;
    uint64_t rtc=__atomic_load_n(&kernel_rtc_next_tick,__ATOMIC_ACQUIRE);
    if(rtc && (!when || rtc<when))when=rtc;
    /* Scheduler reads this summary under its own lock; it never enters the
     * timer index while holding the wait domain. */
    __atomic_store_n(&kernel_timer_fd_next,when,__ATOMIC_RELEASE);
}
static void timer_changed(void)
{
#if BOAROS_MAX_CPUS > 1
    if (kernel_cpu_current()->logical_id) {
        kernel_cpu_notify(arch_smp_cpu(0),ARCH_IPI_DEADLINE);return;
    }
#endif
    kernel_scheduler_deadline_changed();
}

void kernel_rtc_rearm_timer(void)
{
    {
        KERNEL_RAW_SCOPE(guard,&timer_lock);
        timer_publish();
    }
    timer_changed();
}
static void timer_insert(struct kernel_timer_fd *timer)
{
    enum kernel_time_status status=timer->realtime?
        kernel_time_deadline_from_realtime(timer->expires,&timer->deadline.key):
        kernel_time_deadline_from_monotonic(timer->expires,&timer->deadline.key);
    if (status==KERNEL_TIME_STATUS_DEADLINE_PASSED) timer->deadline.key=arch_time_read()+1;
    else if (status) __builtin_trap();
    timer->deadline.left=timer->deadline.right=0;timer->deadline.height=1;timer->indexed=1;
    timer_root=kernel_avl_insert_node(timer_root,&timer->deadline);
}
static void timer_forward(struct kernel_timer_fd *timer)
{
    if (!timer->expired||!timer->interval) return;
    uint64_t now=timer_now(timer);
    uint64_t periods=now>=timer->expires?(now-timer->expires)/timer->interval+1:0;
    timer->event.count+=periods-1;
    uint64_t advance=periods>(UINT64_MAX-timer->expires)/timer->interval?UINT64_MAX:periods*timer->interval;
    timer->expires=advance>INT64_MAX-timer->expires?INT64_MAX:timer->expires+advance;
    timer->expired=0;timer_insert(timer);
}
void kernel_timer_fd_expire(uint64_t now)
{
    uint64_t rtc=__atomic_load_n(&kernel_rtc_next_tick,__ATOMIC_ACQUIRE);
    if(rtc && (int64_t)(now-rtc)>=0) {
        kernel_rtc_expire(now);
        KERNEL_RAW_SCOPE(guard,&timer_lock);
        timer_publish();
    }
    for (;;) {
        struct kernel_wait_cursor cursor={0};struct kernel_timer_fd *timer;int notify;
        {
            KERNEL_RAW_SCOPE(guard,&timer_lock);
            timer=timer_first();
            if (!timer || (int64_t)(now-timer->deadline.key)<0) break;
            /* A backwards clock step can publish before its index update. */
            if(timer_now(timer)<timer->expires) {
                timer_remove(timer);timer_insert(timer);timer_publish();continue;
            }
            timer_remove(timer);timer->expired=1;timer->event.count++;
            notify=kernel_wait_cursor_prepare(&timer->event.waiters,&cursor);
            if (notify) timer->notifications++;
            timer_publish();
        }
        if (notify) {
            kernel_wait_cursor_wake(&cursor,1);
            KERNEL_RAW_SCOPE(guard,&timer_lock);
            if (!timer->notifications) __builtin_trap();
            timer->notifications--;
        }
    }
}
static void timer_reindex(struct kernel_avl_node *node)
{
    if(!node)return;
    struct kernel_avl_node *left=node->left,*right=node->right;
    timer_reindex(left);timer_reindex(right);
    struct kernel_timer_fd *timer=(void *)((char *)node- offsetof(struct kernel_timer_fd,deadline));
    timer_insert(timer);
}
void kernel_timer_fd_reindex(int wall_step)
{
    /* Clock setters serialize these batches; settime and close use timer_lock. */
    struct kernel_timer_fd *notifications=0;
    {
        KERNEL_RAW_SCOPE(guard,&timer_lock);
        struct kernel_avl_node *old=timer_root;timer_root=0;timer_reindex(old);timer_publish();
        uint64_t offset=kernel_time_boot_realtime_offset();
        for(struct kernel_timer_fd *timer=wall_step?cancel_timers:0;timer;timer=timer->cancel_next) {
            if(!timer->canceled&&timer->cancel_offset==offset)continue;
            timer->canceled=1;timer->event.count++;
            /* Close waits for these borrows, including before cursor setup. */
            timer->notifications++;timer->notify_next=notifications;notifications=timer;
        }
    }
    while(notifications) {
        struct kernel_timer_fd *timer=notifications;struct kernel_wait_cursor cursor={0};int notify;
        {
            KERNEL_RAW_SCOPE(guard,&timer_lock);
            notifications=timer->notify_next;timer->notify_next=0;
            notify=kernel_wait_cursor_prepare(&timer->event.waiters,&cursor);
        }
        if(notify)kernel_wait_cursor_wake(&cursor,1);
        {KERNEL_RAW_SCOPE(guard,&timer_lock);if(!timer->notifications)__builtin_trap();timer->notifications--;}
    }
    kernel_timer_fd_expire(arch_time_read());timer_changed();
}
void kernel_timer_fd_clock_changed(void) { kernel_timer_fd_reindex(1); }
static enum kernel_files_status install_event(struct kernel_files *files,
    struct kernel_event_fd *event, uint32_t flags, int64_t *result)
{
    uint32_t fd; int error;
    enum kernel_files_status status=kernel_files_find_free_fd(files,&fd,&error);
    if (status || error) {
        struct kernel_open_file_description *owner=&event->file;
        if (kernel_open_file_release(&owner)) __builtin_trap();
        *result=error; return status;
    }
    KERNEL_FILES_RESERVATION_SCOPE(reservation); reservation.files=files;reservation.fd=fd;
    struct kernel_open_file_description *owner=&event->file;
    status=kernel_files_install_new_owned_at(files,fd,
        (flags&EVENT_CLOEXEC)?KERNEL_FILES_FD_CLOEXEC:0,&owner);
    if (status) { if (kernel_open_file_release(&owner)) __builtin_trap();return status; }
    reservation.files=0;*result=fd;return KERNEL_FILES_STATUS_OK;
}
static int allocate_event(struct kernel_files *files,size_t size,uint32_t kind,uint32_t flags,
    struct kernel_event_fd **owner)
{
    struct kernel_event_fd *event=0;
    enum kernel_heap_status status=kernel_heap_allocate_zeroed(files->heap,1,size,(void **)&event);
    if (status==KERNEL_HEAP_STATUS_EMPTY) return -KERNEL_ENOMEM;
    if (status) __builtin_trap();
    event->file.heap=files->heap;event->file.references=1;event->file.kind=kind;
    event->file.credentials=kernel_credentials_get(kernel_credentials_current());
    event->file.open_flags=2U|(flags&EVENT_NONBLOCK);
    kernel_mutex_init(&event->file.offset_lock,10,(uintptr_t)event);
    kernel_raw_lock_init(&event->lock,KERNEL_RAW_RANK_OBJECT);kernel_wait_queue_init(&event->waiters);
    if (kind==KERNEL_OPEN_FILE_KIND_EVENTFD) {
        struct kernel_counter_fd *counter=(void *)event;
        kernel_wait_queue_init(&counter->readers);kernel_wait_queue_init(&counter->writers);
    }
    *owner=event;return 0;
}
enum kernel_files_status kernel_files_eventfd_create(struct kernel_files *files,
    uint32_t initial, uint32_t flags, int64_t *result)
{
    if (!kernel_files_is_live(files)||!result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    if (flags&~(EVENT_SEMAPHORE|EVENT_NONBLOCK|EVENT_CLOEXEC)) { *result=-KERNEL_EINVAL;return 0; }
    struct kernel_event_fd *event=0;
    int error=allocate_event(files,sizeof(struct kernel_counter_fd),KERNEL_OPEN_FILE_KIND_EVENTFD,flags,&event);
    if (error) { *result=error;return 0; }
    event->count=initial;event->semaphore=!!(flags&EVENT_SEMAPHORE);
    return install_event(files,event,flags,result);
}
void kernel_event_fd_close(struct kernel_open_file_description *file)
{
    struct kernel_event_fd *event=event_of(file);
    if (is_timer(event)) {
        { KERNEL_RAW_SCOPE(guard,&timer_lock);struct kernel_timer_fd *timer=(void *)event;
          timer_cancel_registration(timer,0);timer_remove(timer);timer_publish(); }
        timer_changed();
    }
    struct kernel_wait_queue *queues[3]={&event->waiters,0,0};unsigned count=1;
    if (!is_timer(event)) { struct kernel_counter_fd *counter=(void *)event;queues[1]=&counter->readers;queues[2]=&counter->writers;count=3; }
    for(unsigned i=0;i<count;i++) if(kernel_wait_queue_close(queues[i])) __builtin_trap();
    /* A timer callback may already have selected a wait cursor before close
     * detached it. Its real borrow keeps the object until notification ends. */
    for (unsigned i=0;i<count;i++) for (;;) {
        int pending=0;
        if (is_timer(event)) { KERNEL_RAW_SCOPE(guard,&timer_lock);pending=((struct kernel_timer_fd *)event)->notifications!=0; }
        if (pending) { if (kernel_scheduler_yield_current()) __builtin_trap();continue; }
        enum kernel_scheduler_status status=kernel_wait_queue_destroy(queues[i]);
        if (!pending && status==KERNEL_SCHEDULER_STATUS_OK) break;
        if (status!=KERNEL_SCHEDULER_STATUS_BUSY) __builtin_trap();
        if (kernel_scheduler_yield_current()) __builtin_trap();
    }
}
void kernel_event_fd_signal(struct kernel_open_file_description *file)
{
    struct kernel_event_fd *event=event_of(file);
    struct kernel_counter_fd *counter=(void *)event;
    struct kernel_wait_cursor poll={0},readers={0};
    int wake_poll,wake_readers;
    {
        KERNEL_RAW_SCOPE(guard,&event->lock);
        if (event->count!=UINT64_MAX)
            __atomic_store_n(&event->count,event->count+1,__ATOMIC_RELEASE);
        wake_poll=kernel_wait_cursor_prepare(&event->waiters,&poll);
        wake_readers=kernel_wait_cursor_prepare(&counter->readers,&readers);
    }
    if (wake_poll) kernel_wait_cursor_wake(&poll,1);
    if (wake_readers) kernel_wait_cursor_wake(&readers,1);
}
static inline uint32_t counter_ready(uint64_t count)
{
    return (count==UINT64_MAX ? KERNEL_POLLERR : 0U) |
        (count ? KERNEL_POLLIN : 0U) | (count<UINT64_MAX-1 ? KERNEL_POLLOUT : 0U);
}

uint32_t kernel_event_fd_poll(struct kernel_open_file_description *file,uint32_t requested,struct kernel_wait_queue **queue)
{
    struct kernel_event_fd *event=event_of(file);
    /* A pure eventfd query samples one word. Writers serialize the update
     * with waiter registration and publish it before notifying observers. */
    if (!queue && !is_timer(event))
        return counter_ready(__atomic_load_n(&event->count,__ATOMIC_ACQUIRE));
    KERNEL_RAW_SCOPE(guard,event_lock(event));
    if (queue) {
        *queue=&event->waiters;
        if (!is_timer(event)) {
            struct kernel_counter_fd *counter=(void *)event;
            int read=!!(requested&(KERNEL_POLLIN|KERNEL_POLLRDNORM));
            int write=!!(requested&(KERNEL_POLLOUT|KERNEL_POLLWRNORM));
            if(read&&!write)*queue=&counter->readers;
            else if(write&&!read)*queue=&counter->writers;
        }
    }
    return is_timer(event) ? (event->count ? KERNEL_POLLIN : 0U) : counter_ready(event->count);
}
/* The actual caller holds the OFD. State and registration share the object
 * lock, while user faults, callback invocation and parking happen outside it. */
static int event_transfer(struct kernel_event_fd *event,uint64_t *value,int writing,uint32_t flags)
{
    int interrupted=0;
    for (;;) {
        struct kernel_wait_token token={0};struct kernel_wait_cursor cursor={0},directed={0};
        int wait=0,notify=0,notify_directed=0;
        {
            KERNEL_RAW_SCOPE(guard,event_lock(event));
            wait=writing ? *value>=UINT64_MAX-event->count : !event->count;
            if(!writing&&is_timer(event)&&(!wait||interrupted||(flags&EVENT_NONBLOCK))&&timer_canceled((void *)event)) {
                event->count=0;((struct kernel_timer_fd *)event)->expired=0;return -KERNEL_ECANCELED;
            }
            if (wait) {
                if(interrupted)return -KERNEL_ERESTARTSYS;
                if (flags&EVENT_NONBLOCK) return -KERNEL_EAGAIN;
                struct kernel_wait_queue *queue=&event->waiters;
                if (!is_timer(event)) {struct kernel_counter_fd *counter=(void *)event;queue=writing?&counter->writers:&counter->readers;}
                if (kernel_wait_prepare(queue,0,1,&token)) __builtin_trap();
            } else {
                if (writing) __atomic_store_n(&event->count,event->count+*value,__ATOMIC_RELEASE);
                else {
                    if (is_timer(event)) timer_forward((void *)event);
                    *value=event->semaphore?1:event->count;
                    __atomic_store_n(&event->count,event->count-*value,__ATOMIC_RELEASE);
                    if (is_timer(event)) { ((struct kernel_timer_fd *)event)->expired=0;timer_publish(); }
                }
                if (!is_timer(event)) {
                    struct kernel_counter_fd *counter=(void *)event;
                    notify=kernel_wait_cursor_prepare(&event->waiters,&cursor);
                    notify_directed=kernel_wait_cursor_prepare(writing?&counter->readers:&counter->writers,&directed);
                }
            }
        }
        if (notify) kernel_wait_cursor_wake(&cursor,1);
        if (notify_directed) kernel_wait_cursor_wake(&directed,1);
        if (!wait && is_timer(event)) timer_changed();
        if (!wait) return interrupted&&!*value?-KERNEL_ERESTARTSYS:0;
        enum kernel_wait_wake_reason reason;
        enum kernel_scheduler_status status=kernel_wait_park(&token,&reason);
        if (kernel_wait_finish(&token)||status) __builtin_trap();
        if (reason==KERNEL_WAIT_SIGNALLED) {
            if(writing||!is_timer(event))return -KERNEL_ERESTARTSYS;
            /* timerfd consumes cancellation or ticks already published when
             * the wait ended, even when a signal won the wait token first. */
            interrupted=1;
        }
    }
}
int64_t kernel_event_fd_io(struct kernel_open_file_description *file,struct kernel_mm *mm,
    const struct kernel_uaccess_iovec *iov,size_t count,uint64_t length,int writing)
{
    struct kernel_event_fd *event=event_of(file);
    uint32_t flags=kernel_open_file_flags(file);
    if (writing && is_timer(event)) return -KERNEL_EINVAL;
    if (!writing) {
        if (length<8) return -KERNEL_EINVAL;
        uint64_t value=0;int error=event_transfer(event,&value,0,flags);
        if (error) { if(error==-KERNEL_ERESTARTSYS)kernel_signal_note_syscall_restart(kernel_task_current());return error; }
        if(is_timer(event)&&!value)return 0;
        struct kernel_uaccess_iov_cursor cursor={iov,count,0,0};size_t copied=0;
        enum kernel_uaccess_status access=kernel_copy_to_user_iov(mm,&cursor,&value,8,&copied);
        if (access && access!=KERNEL_UACCESS_STATUS_FAULT) __builtin_trap();
        /* Linux eventfd consumes the count before copy, including EFAULT. */
        return is_timer(event) ? (copied?(int64_t)copied:-KERNEL_EFAULT) : copied==8?8:-KERNEL_EFAULT;
    }
    int64_t done=0;
    for (size_t i=0;i<count;i++) {
        if (!iov[i].length&&count>1) continue;
        if (iov[i].length!=8) return done?done:-KERNEL_EINVAL;
        uint64_t value=0;size_t copied=0;
        enum kernel_uaccess_status access=kernel_copy_from_user(mm,&value,iov[i].base,8,&copied);
        if (access==KERNEL_UACCESS_STATUS_FAULT) return done?done:-KERNEL_EFAULT;
        if (access||copied!=8) __builtin_trap();
        if (value==UINT64_MAX) return done?done:-KERNEL_EINVAL;
        int error=event_transfer(event,&value,1,flags);
        if (error) { if(!done&&error==-KERNEL_ERESTARTSYS)kernel_signal_note_syscall_restart(kernel_task_current());return done?done:error; }
        done+=8;
    }
    return done;
}
struct event_timespec { int64_t seconds,nanoseconds; };
struct event_itimerspec { struct event_timespec interval,value; };
static int copy_event(struct kernel_mm *mm,void *data,uint64_t address,size_t size,int output)
{
    size_t copied=0;
    enum kernel_uaccess_status status=output?kernel_copy_to_user(mm,address,data,size,&copied):kernel_copy_from_user(mm,data,address,size,&copied);
    if (status==KERNEL_UACCESS_STATUS_FAULT) return -KERNEL_EFAULT;
    if (status||copied!=size) __builtin_trap();
    return 0;
}
static int valid_time(struct event_timespec t)
{ return t.seconds>=0&&t.nanoseconds>=0&&t.nanoseconds<1000000000; }
static uint64_t time_ns(struct event_timespec t)
{
    if ((uint64_t)t.seconds>(INT64_MAX-(uint64_t)t.nanoseconds)/1000000000) return INT64_MAX;
    return (uint64_t)t.seconds*1000000000+(uint64_t)t.nanoseconds;
}
static struct event_timespec time_spec(uint64_t ns)
{ return (struct event_timespec){ns/1000000000,ns%1000000000}; }
enum kernel_files_status kernel_files_timerfd_create(struct kernel_files *files,
    int32_t clock,uint32_t flags,int64_t *result)
{
    if (!kernel_files_is_live(files)||!result) return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    int alarm = kernel_clock_is_alarm(clock);
    if ((clock != KERNEL_CLOCK_REALTIME && clock != KERNEL_CLOCK_MONOTONIC &&
         clock != KERNEL_CLOCK_BOOTTIME && !alarm) ||
        (flags & ~(EVENT_NONBLOCK | EVENT_CLOEXEC))) {
        *result = -KERNEL_EINVAL;
        return 0;
    }
    if (alarm && !kernel_credentials_capable(kernel_credentials_current(), KERNEL_CAP_WAKE_ALARM)) {
        *result = -KERNEL_EPERM;
        return 0;
    }
    struct kernel_event_fd *event=0;
    int error=allocate_event(files,sizeof(struct kernel_timer_fd),KERNEL_OPEN_FILE_KIND_TIMERFD,flags,&event);
    if (error) { *result=error;return 0; }
    ((struct kernel_timer_fd *)event)->clock=(uint32_t)clock;
    ((struct kernel_timer_fd *)event)->cancel_offset=kernel_time_boot_realtime_offset();
    return install_event(files,event,flags,result);
}
static enum kernel_files_status timer_time(struct kernel_files *files,struct kernel_mm *mm,
    int32_t fd,uint32_t flags,uint64_t input,uint64_t output,int setting,int64_t *result)
{
    struct event_itimerspec new={0},old={0};
    if (setting) {
        *result=copy_event(mm,&new,input,sizeof(new),0);
        if (*result) return 0;
        if ((flags&~3U)||!valid_time(new.interval)||!valid_time(new.value)) { *result=-KERNEL_EINVAL;return 0; }
    }
    KERNEL_FILES_PIN_SCOPE(pin);
    struct kernel_open_file_description *file=kernel_files_hold_fd(files,fd,&pin);
    if (!file) { *result=-KERNEL_EBADF;return 0; }
    if (file->kind!=KERNEL_OPEN_FILE_KIND_TIMERFD) { *result=-KERNEL_EINVAL;return 0; }
    struct kernel_timer_fd *timer=(void *)file;
    if (setting && kernel_clock_is_alarm(timer->clock) &&
        !kernel_credentials_capable(kernel_credentials_current(), KERNEL_CAP_WAKE_ALARM)) {
        *result = -KERNEL_EPERM;
        return 0;
    }
    struct kernel_wait_cursor cursor={0};int notify=0,error=0;
    {
        KERNEL_RAW_SCOPE(guard,&timer_lock);
        if (setting)
            timer_cancel_registration(timer,
                (timer->clock == KERNEL_CLOCK_REALTIME || timer->clock == KERNEL_CLOCK_REALTIME_ALARM) &&
                (flags & 3U) == 3U);
        timer_forward(timer);
        uint64_t now=timer_now(timer);
        old.interval=time_spec(timer->interval);
        old.value=time_spec(timer->expires>now?timer->expires-now:0);
        if (setting) {
            timer_remove(timer);timer->event.count=0;timer->expired=0;
            timer->interval=time_ns(new.interval);timer->expires=time_ns(new.value);timer->flags=flags;
            timer->realtime=kernel_time_timer_domain(timer->clock, flags & 1U)==KERNEL_TIME_REALTIME;
            now=timer_now(timer);
            if (timer->expires) {
                if (!(flags & 1U))
                    timer->expires = now >= (uint64_t)INT64_MAX ||
                                     timer->expires > (uint64_t)INT64_MAX - now ?
                                     INT64_MAX : timer->expires + now;
                if (timer->expires<=now) { timer->expired=1;timer->event.count=1;notify=kernel_wait_cursor_prepare(&timer->event.waiters,&cursor); }
                else timer_insert(timer);
                if(timer_canceled(timer))error=-KERNEL_ECANCELED;
            }
        }
        timer_publish();
    }
    if (notify) kernel_wait_cursor_wake(&cursor,1);
    timer_changed();
    *result=error?error:(!setting||output)?copy_event(mm,&old,output,sizeof(old),1):0;
    return 0;
}
enum kernel_files_status kernel_files_timerfd_settime(struct kernel_files *files,struct kernel_mm *mm,
    int32_t fd,uint32_t flags,uint64_t input,uint64_t output,int64_t *result)
{ return timer_time(files,mm,fd,flags,input,output,1,result); }
enum kernel_files_status kernel_files_timerfd_gettime(struct kernel_files *files,struct kernel_mm *mm,
    int32_t fd,uint64_t output,int64_t *result)
{ return timer_time(files,mm,fd,0,0,output,0,result); }
