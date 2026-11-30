#define BOAROS_HOST_IRQ_STATE 1
#include "../../kernel/sched/private.h"
#include "../../kernel/signal_pending.h"
#include <kernel/posix_timer.h>
#include <kernel/credentials.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
_Thread_local uintptr_t network_host_irq=RISCV_SSTATUS_SIE;
struct kernel_raw_lock kernel_wait_domain={.rank=KERNEL_RAW_RANK_SCHEDULER,.initialized=KERNEL_RAW_INITIALIZED};
static struct kernel_heap heap;
static struct kernel_task task;
static struct kernel_pid pid;
static struct kernel_pid_member members[2];
static uint64_t now_ns;
static uint64_t wall_offset;
static uint64_t tai_offset;
static unsigned live,ignored,allocation_calls,allocation_fail,cpu_samples;
static uint64_t ignored_signals, ignored_thread_signals;
static unsigned *restore_order, restored_count;
static int detach_recipient;
static uint64_t cpu_user,cpu_kernel;
static pthread_barrier_t entered,released;
static _Thread_local int hold_clock;
static void gate(pthread_barrier_t *p){int r=pthread_barrier_wait(p);assert(!r||r==PTHREAD_BARRIER_SERIAL_THREAD);}
uint64_t kernel_time_monotonic_ns(void)
{
    if(hold_clock&&!kernel_cpu_current()->raw_locks){hold_clock=0;gate(&entered);gate(&released);}
    return __atomic_load_n(&now_ns,__ATOMIC_RELAXED);
}
uint64_t kernel_time_realtime_ns(void){return kernel_time_monotonic_ns()+wall_offset;}
uint64_t kernel_time_tai_ns(void){return kernel_time_realtime_ns()+tai_offset;}
uint64_t kernel_time_boot_realtime_offset(void){return wall_offset;}
uint64_t riscv_time_read(void){return kernel_time_monotonic_ns()/100;}
enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t ns,uint64_t *out)
{if(ns<=kernel_time_monotonic_ns())return KERNEL_TIME_STATUS_DEADLINE_PASSED;*out=(ns+99)/100;return 0;}
enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns,uint64_t *out)
{if(ns<=kernel_time_realtime_ns()){*out=riscv_time_read()+1;return KERNEL_TIME_STATUS_DEADLINE_PASSED;}return kernel_time_deadline_from_monotonic(ns-wall_offset,out);}
enum kernel_time_status kernel_time_deadline_from_tai(uint64_t ns,uint64_t *out)
{return kernel_time_deadline_from_realtime(ns>tai_offset?ns-tai_offset:0,out);}
void kernel_scheduler_deadline_changed(void){assert(!kernel_cpu_current()->raw_locks);}
void kernel_cpu_flush_notifications(void){assert(!kernel_cpu_current()->outbound);}
struct kernel_cpu *riscv_smp_cpu(uint32_t n){assert(!n);return kernel_cpu_current();}
void kernel_cpu_notify(struct kernel_cpu *cpu,unsigned event){(void)cpu;(void)event;abort();}
enum kernel_heap_status kernel_heap_allocate_zeroed(struct kernel_heap *h,size_t n,size_t size,void **out)
{assert(h==&heap&&!kernel_cpu_current()->raw_locks);allocation_calls++;if(detach_recipient&&task.storage_borrows){detach_recipient=0;pid.members[KERNEL_PID_TID]=NULL;}if(allocation_fail)return KERNEL_HEAP_STATUS_EMPTY;*out=calloc(n,size);assert(*out);__atomic_fetch_add(&live,1,__ATOMIC_RELAXED);return 0;}
void kernel_heap_release(struct kernel_heap *h,void *p)
{assert(h==&heap&&p&&!kernel_cpu_current()->raw_locks);free(p);assert(__atomic_fetch_sub(&live,1,__ATOMIC_RELAXED));}
void scheduler_task_get_locked(struct kernel_task *t){assert(t==&task);t->storage_borrows++;}
void scheduler_task_put(struct kernel_task *t){assert(t==&task);KERNEL_RAW_SCOPE(g,&kernel_wait_domain);assert(t->storage_borrows);t->storage_borrows--;}
struct kernel_pid *process_identity(const struct kernel_task *t,enum kernel_pid_role role)
{assert(t==&task&&(role==KERNEL_PID_TID||role==KERNEL_PID_TGID));return &pid;}
static struct kernel_pid_registry view;
struct kernel_pid_registry *process_pid_active(const struct kernel_task *t)
{assert(t==&task);return &view;}
struct kernel_task *process_find_identity_in(kernel_pid_t n,enum kernel_pid_role role,struct kernel_pid_registry *v)
{assert(role==KERNEL_PID_TID&&v==&view);return n==1?&task:0;}
void kernel_pid_get(struct kernel_pid *p){assert(p==&pid);p->references++;}
void kernel_task_identity_put(struct kernel_pid *p){assert(p==&pid);KERNEL_RAW_SCOPE(g,&kernel_wait_domain);assert(p->references>1);p->references--;}
int scheduler_cpu_clock_resolve(struct kernel_task *t,int32_t c,int strict,struct scheduler_cpu_clock *out)
{assert(t==&task&&strict);if(c!=2&&c!=3)return -KERNEL_EINVAL;kernel_pid_get(&pid);*out=(struct scheduler_cpu_clock){&pid,2,c==3};return 0;}
int scheduler_cpu_clock_sample(const struct scheduler_cpu_clock *c,struct kernel_task_usage *u)
{assert(c->identity==&pid&&!kernel_cpu_current()->raw_locks);cpu_samples++;
 if(task.proc_exiting)return -KERNEL_ESRCH;
 *u=(struct kernel_task_usage){.user_ns=cpu_user,.kernel_ns=cpu_kernel};return 0;}
unsigned signal_cpu_timer_check_locked(struct kernel_task *t,const struct kernel_task_usage *u)
{assert(t==&task&&u->user_ns==cpu_user&&kernel_cpu_current()->raw_locks);return 0;}
static unsigned rt_checks;
unsigned scheduler_rt_limit_check_locked(struct kernel_task *t)
{
    assert(t==&task&&kernel_cpu_current()->raw_locks);
    if(t->resource_flags&KERNEL_RESOURCE_RTTIME_DUE){
        rt_checks++;t->resource_flags&=~KERNEL_RESOURCE_RTTIME_DUE;
        scheduler_cpu_timer_update_locked(t,1);
    }
    return 0;
}
void signal_cpu_timer_notify(struct kernel_task *t,unsigned fired){assert(t==&task&&!fired);}
void signal_timer_notify(struct kernel_task *t,unsigned sig){(void)t;(void)sig;abort();}
static int timer_ignored(int thread, unsigned sig)
{
    uint64_t mask = ignored_signals | (thread ? ignored_thread_signals : 0);
    return ignored || (mask & (UINT64_C(1) << (sig - 1)));
}
int signal_timer_disposition_ignored_locked(struct kernel_pid *p,int thread,unsigned sig)
{assert(p==&pid);return timer_ignored(thread,sig);}
int signal_timer_post_locked(struct kernel_pid *p,int thread,struct signal_queue_record *record,struct kernel_wait_cursor *cursor,struct kernel_task **wake)
{
    assert(p==&pid);(void)cursor;*wake=0;
    if (timer_ignored(thread,record->info.signal)) return 2;
    if (restore_order) {
        assert(restored_count < 5);
        restore_order[restored_count++] = record->info.sender;
    }
    signal_pending_post_timer_locked(&task,!thread,record);return 1;
}
void kernel_wait_cursor_wake(struct kernel_wait_cursor *cursor,int all){(void)cursor;(void)all;abort();}
enum kernel_scheduler_status kernel_scheduler_wake_signal(struct kernel_task *t){(void)t;abort();}
static unsigned sleep_mode,sleep_notified;
enum kernel_scheduler_status kernel_wait_prepare(struct kernel_wait_queue *q,uint64_t deadline,int interruptible,struct kernel_wait_token *token)
{assert(!q&&!deadline&&interruptible&&kernel_cpu_current()->raw_locks);*token=(struct kernel_wait_token){&task,1};return 0;}
int kernel_wait_notify_locked(const struct kernel_wait_token *token,uint32_t reason)
{assert(token->task==&task&&reason==KERNEL_WAIT_WOKEN&&kernel_cpu_current()->raw_locks);sleep_notified++;return 1;}
enum kernel_scheduler_status kernel_wait_park(const struct kernel_wait_token *token,enum kernel_wait_wake_reason *reason)
{
    assert(token->task==&task&&!kernel_cpu_current()->raw_locks&&task.cpu_sleep);
    if(!sleep_mode){cpu_user=500;scheduler_cpu_timer_expire();assert(sleep_notified==1);*reason=KERNEL_WAIT_WOKEN;}
    else *reason=KERNEL_WAIT_SIGNALLED;
    return 0;
}
enum kernel_scheduler_status kernel_wait_finish(struct kernel_wait_token *token)
{assert(token->task==&task&&!kernel_cpu_current()->raw_locks&&!task.cpu_sleep);*token=(struct kernel_wait_token){0};return 0;}
static uint64_t count(void){KERNEL_RAW_SCOPE(g,&kernel_wait_domain);return kernel_signal_pending_count_locked(&task);}
static struct kernel_resource_limits limits;
static void init(void)
{
    task=(struct kernel_task){0};task.group_leader=&task;task.group_members=1;task.files.heap=&heap;
    task.limits=&limits;
    limits.values[KERNEL_RLIMIT_CPU]=(struct kernel_rlimit64){KERNEL_RLIM_INFINITY,KERNEL_RLIM_INFINITY};
    task.limits->values[KERNEL_RLIMIT_SIGPENDING]=(struct kernel_rlimit64){4096,4096};task.tid=1;
    pid=(struct kernel_pid){.number=1,.references=1,.generation=1};
    for(unsigned r=0;r<2;r++){members[r]=(struct kernel_pid_member){.identity=&pid,.role=r,.task=&task};pid.members[r]=&members[r];}
    ignored=allocation_fail=cpu_samples=0;cpu_user=cpu_kernel=0;now_ns=1000000000;wall_offset=1000000000000ULL;
    ignored_signals=ignored_thread_signals=0;restore_order=NULL;restored_count=0;
}
static void finish(void)
{kernel_posix_timers_exec(&task);kernel_signal_pending_cleanup(&task);assert(!count()&&!live&&!task.storage_borrows&&pid.references==1&&!kernel_posix_timer_deadline());}
static int create_timer(int clock,int sig)
{
    struct kernel_posix_event event={.notify=0,.signal=sig,.value=0x12345678};int32_t id;
    struct kernel_posix_timer *t;assert(!kernel_posix_timer_prepare(&task,clock,&event,&id,&t));kernel_posix_timer_publish(t,1);return id;
}
static void arm(int id,uint64_t value,uint64_t interval)
{
    struct kernel_posix_itimerspec in={.value={value/1000000000,value%1000000000},.interval={interval/1000000000,interval%1000000000}},old;
    assert(!kernel_posix_timer_set(&task,id,1,&in,&old));
}
static void expire(uint64_t now){now_ns=now;kernel_posix_timer_expire(now/100+1);}
static struct kernel_signal_wait_info take(unsigned sig)
{
    struct kernel_signal_wait_info out;struct signal_pending_prepared p={0};
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);signal_pending_take_locked(&task,1,sig,&out,&p);}
    signal_pending_finish(&p);return out;
}
static void reservation_and_mixed(void)
{
    init();int a=create_timer(1,10),b=create_timer(1,10);assert(count()==2);
    struct signal_pending_prepared p={0};struct kernel_signal_wait_info info={.signal=10,.code=0,.sender=42};
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);assert(!signal_pending_post_locked(&task,1,&task,&info,0,&p));}
    signal_pending_finish(&p);assert(count()==3);
    task.limits->values[KERNEL_RLIMIT_SIGPENDING].current=0;allocation_fail=1;unsigned allocations=allocation_calls;
    arm(a,now_ns+100,0);arm(b,now_ns+200,0);expire(now_ns+200);
    assert(allocation_calls==allocations);allocation_fail=0;
    assert(take(10).sender==42&&count()==2);
    info=take(10);assert(info.code==-2&&info.sender==(unsigned)a);
    info=take(10);assert(info.code==-2&&info.sender==(unsigned)b&&!task.group_pending&&count()==2);
    assert(!kernel_posix_timer_delete(&task,a)&&!kernel_posix_timer_delete(&task,b));finish();
}
static void stale_and_ignored(void)
{
    init();int id=create_timer(1,36);arm(id,now_ns+100,100);expire(now_ns+100);
    arm(id,now_ns+1000000,0);assert(!take(36).signal&&count()==1);
    expire(now_ns+1000000);assert(!kernel_posix_timer_delete(&task,id)&&count()==1);
    assert(!take(36).signal&&!count());finish();
    init();ignored=1;id=create_timer(1,36);arm(id,now_ns+100,100);expire(now_ns+100);
    assert(!task.group_pending&&!kernel_posix_timer_deadline()&&count()==1);
    now_ns+=100000;ignored=0;kernel_posix_timer_unignore(&task,36);expire(now_ns+100);
    struct kernel_signal_wait_info out=take(36);assert(out.signal==36&&out.uid>=1000);
    assert(!kernel_posix_timer_delete(&task,id));finish();
}

static void parked_signal_selection(void)
{
    init();
    ignored = 1;
    int owner = create_timer(1,37), first = create_timer(1,36), other = create_timer(1,37);
    struct kernel_posix_event event = {.notify=4,.signal=36,.tid=1};
    int32_t thread;
    struct kernel_posix_timer *timer;
    assert(!kernel_posix_timer_prepare(&task,1,&event,&thread,&timer));
    kernel_posix_timer_publish(timer,1);
    int latest = create_timer(1,36), removed = create_timer(1,37);
    arm(owner,now_ns+100,1000);arm(first,now_ns+200,1000);
    arm(other,now_ns+300,1000);arm(thread,now_ns+400,1000);
    arm(latest,now_ns+500,1000);arm(removed,now_ns+600,1000);
    expire(now_ns+600);
    assert(!task.signal_pending && !task.group_pending && !kernel_posix_timer_deadline());
    assert(!kernel_posix_timer_delete(&task,removed));
    /* The oldest signal-37 timer leaves while its signal bucket still has a member. */
    assert(!kernel_posix_timer_delete(&task,owner));

    unsigned order[5];
    restore_order = order;
    ignored = 0;
    ignored_signals = UINT64_C(1) << 36;
    ignored_thread_signals = UINT64_C(1) << 35;
    kernel_posix_timer_unignore(&task,36);
    assert(restored_count == 2 && order[0] == (unsigned)latest && order[1] == (unsigned)first);
    assert(!task.signal_pending && !(task.group_pending & (UINT64_C(1)<<36)));
    assert(take(36).sender == (unsigned)latest && take(36).sender == (unsigned)first);

    ignored_signals = ignored_thread_signals = 0;
    kernel_posix_timer_unignore(&task,0);
    assert(restored_count == 4 && order[2] == (unsigned)thread && order[3] == (unsigned)other);
    assert(take(37).sender == (unsigned)other);
    struct kernel_signal_wait_info out;
    struct signal_pending_prepared prepared = {0};
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);signal_pending_take_locked(&task,0,36,&out,&prepared);}
    signal_pending_finish(&prepared);
    assert(out.signal == 36 && out.sender == (unsigned)thread &&
           !task.signal_pending && !task.group_pending);
    restore_order = NULL;
    finish();
}
static void clear_batch_and_exec(void)
{
    init();int ids[32];for(unsigned i=0;i<32;i++){ids[i]=create_timer(1,10);arm(ids[i],now_ns+100,100);}
    expire(now_ns+100);assert(count()==32);ignored=1;
    struct signal_pending_prepared p={0};int more;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);more=signal_pending_ignore_locked(&task,1,UINT64_C(1)<<9,&p);}
    signal_pending_finish(&p);assert(more&&count()==32);
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);assert(!signal_pending_ignore_locked(&task,1,UINT64_C(1)<<9,&p));}
    signal_pending_finish(&p);ignored=0;kernel_posix_timer_unignore(&task,0);
    unsigned seen[32]={0};
    for(unsigned i=0;i<32;i++){struct kernel_signal_wait_info out=take(10);assert(out.signal==10&&out.sender<32&&!seen[out.sender]++);}
    assert(!task.group_pending&&count()==32);
    for(unsigned i=0;i<32;i++)assert(!kernel_posix_timer_delete(&task,ids[i]));
    finish();
    init();int id=create_timer(1,36);struct kernel_signal_wait_info info={.signal=36,.code=-1,.value=7};
    signal_pending_prepare(&task,1,&task,&heap,&info,1,&p);
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);assert(!signal_pending_post_locked(&task,1,&task,&info,1,&p));}
    signal_pending_finish(&p);info.code=-2;
    signal_pending_prepare(&task,1,&task,&heap,&info,1,&p);
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);assert(!signal_pending_post_locked(&task,1,&task,&info,1,&p));}
    signal_pending_finish(&p);arm(id,now_ns+100,0);expire(now_ns+100);assert(count()==3);
    kernel_posix_timers_exec(&task);signal_pending_flush_timers(&task);assert(count()==1);
    info=take(36);assert(info.signal==36&&info.code==-1&&info.value==7);finish();
}
static int changing_id;
static void *delete_during_completion(void *unused)
{(void)unused;gate(&entered);assert(!kernel_posix_timer_delete(&task,changing_id)&&count()==1);gate(&released);return 0;}
static void completion_owner(void)
{
    init();changing_id=create_timer(1,36);arm(changing_id,now_ns+100,100);expire(now_ns+100);
    assert(!pthread_barrier_init(&entered,0,2)&&!pthread_barrier_init(&released,0,2));pthread_t other;
    assert(!pthread_create(&other,0,delete_during_completion,0));hold_clock=1;
    struct kernel_signal_wait_info info=take(36);assert(info.signal==36&&info.sender==(unsigned)changing_id);
    assert(!pthread_join(other,0)&&!count()&&!kernel_posix_timer_deadline());
    assert(!pthread_barrier_destroy(&entered)&&!pthread_barrier_destroy(&released));finish();
}
static void *reset_during_completion(void *unused)
{
    (void)unused;gate(&entered);arm(changing_id,now_ns+100,0);expire(now_ns+100);
    assert(count()==1);gate(&released);return 0;
}
static void completion_reset(void)
{
    init();changing_id=create_timer(1,36);arm(changing_id,now_ns+100,100);expire(now_ns+100);
    assert(!pthread_barrier_init(&entered,0,2)&&!pthread_barrier_init(&released,0,2));pthread_t other;
    assert(!pthread_create(&other,0,reset_during_completion,0));hold_clock=1;
    struct kernel_signal_wait_info out=take(36);assert(out.signal==36);
    assert(!pthread_join(other,0)&&count()==1&&!kernel_posix_timer_overrun(&task,changing_id));
    out=take(36);assert(out.signal==36&&!out.uid&&!task.group_pending);
    assert(!kernel_posix_timer_delete(&task,changing_id));
    assert(!pthread_barrier_destroy(&entered)&&!pthread_barrier_destroy(&released));finish();
}
static void cpu_thresholds(void)
{
    init();int ids[3];struct kernel_posix_event event={.notify=0,.signal=36};
    for(unsigned i=0;i<3;i++) {
        struct kernel_posix_timer *t;assert(!kernel_posix_timer_prepare(&task,2,&event,&ids[i],&t));
        kernel_posix_timer_publish(t,1);arm(ids[i],100+i,100);
    }
    unsigned before=cpu_samples;cpu_user=101;allocation_fail=1;
    scheduler_cpu_timer_expire();assert(cpu_samples==before+1);allocation_fail=0;
    struct kernel_signal_wait_info out=take(36);assert(out.signal==36&&out.sender==(unsigned)ids[0]);
    out=take(36);assert(out.signal==36&&out.sender==(unsigned)ids[1]);
    assert(!task.group_pending);
    cpu_user=1000;scheduler_cpu_timer_expire();out=take(36);assert(out.signal==36&&out.uid>=8);
    task.proc_exiting=1;kernel_posix_cpu_target_exit(&task);assert(!task.cpu_timer_index[0].indexed);
    struct kernel_posix_itimerspec setting={.value={0,1}},old;
    for(unsigned i=0;i<3;i++) {
        assert(!kernel_posix_timer_get(&task,ids[i],&old)&&!old.value.nanoseconds&&!old.interval.nanoseconds);
        assert(kernel_posix_timer_set(&task,ids[i],0,&setting,&old)==-KERNEL_ESRCH);
        assert(!kernel_posix_timer_delete(&task,ids[i]));
    }
    finish();
}
static void changed_uid_reservation(void)
{
    init();int id=create_timer(1,36);
    struct kernel_credentials user=*kernel_credentials_initial();
    user.uid=1000;user.account=kernel_uid_account_get(&heap,user.uid);assert(user.account);
    task.credentials=&user;
    assert(!count() && kernel_credentials_initial()->account->pending==1);
    arm(id,now_ns+100,0);expire(now_ns+100);
    assert(take(36).signal==36 && !count() && kernel_credentials_initial()->account->pending==1);
    assert(!kernel_posix_timer_delete(&task,id));
    assert(!kernel_credentials_initial()->account->pending);
    task.credentials=kernel_credentials_initial();kernel_uid_account_put(user.account);finish();
}
static void cpu_sleep_owner(void)
{
    init();uint64_t deadline,remaining;unsigned charges=count();
    sleep_mode=sleep_notified=0;
    assert(!kernel_posix_cpu_sleep(&task,2,0,100,&deadline,&remaining));
    assert(deadline==100&&!remaining&&!task.cpu_sleep&&!task.cpu_timer_index[0].indexed&&count()==charges);
    cpu_user=100;sleep_mode=1;
    assert(kernel_posix_cpu_sleep(&task,2,1,800,&deadline,&remaining)==-KERNEL_ERESTARTSYS);
    assert(deadline==800&&remaining==700&&!task.cpu_sleep&&!task.cpu_timer_index[0].indexed&&count()==charges);
    allocation_fail=1;
    assert(kernel_posix_cpu_sleep(&task,2,1,800,&deadline,&remaining)==-KERNEL_ENOMEM);
    allocation_fail=0;finish();
}
static void rttime_index_only(void)
{
    init();unsigned sampled=cpu_samples;rt_checks=0;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
     task.resource_flags|=KERNEL_RESOURCE_RTTIME_DUE;
     scheduler_cpu_timer_update_locked(&task,1);}
    assert(task.cpu_timer_index[1].indexed);
    scheduler_cpu_timer_expire();
    assert(rt_checks==1&&cpu_samples==sampled&&!task.cpu_timer_index[1].indexed);
    assert(!task.storage_borrows&&pid.references==1);finish();
}
static void retired_kernel_worker(void)
{
    /* Kernel workers have no userspace limit owner, including at collection. */
    struct kernel_task worker={.proc_exiting=1};
    kernel_posix_timers_exit(&worker);
    assert(!worker.cpu_timer_index[0].indexed && !worker.cpu_timer_index[1].indexed);
    assert(!worker.limits && !live);
}
static uint64_t remaining(int id)
{
    struct kernel_posix_itimerspec out;assert(!kernel_posix_timer_get(&task,id,&out));
    return (uint64_t)out.value.seconds*1000000000+(uint64_t)out.value.nanoseconds;
}
static void clock_steps(void)
{
    init();int relative=create_timer(0,36),absolute=create_timer(0,36),monotonic=create_timer(1,36);
    struct kernel_posix_itimerspec in={.value={0,1000}},old;
    assert(!kernel_posix_timer_set(&task,relative,0,&in,&old));
    arm(absolute,kernel_time_realtime_ns()+2000,0);arm(monotonic,now_ns+3000,0);
    uint64_t first=kernel_posix_timer_deadline();
    wall_offset-=500;kernel_posix_timer_clock_changed();
    assert(remaining(relative)==1000&&remaining(absolute)==2500&&remaining(monotonic)==3000&&kernel_posix_timer_deadline()==first);
    wall_offset+=3000;kernel_posix_timer_clock_changed();kernel_posix_timer_expire(riscv_time_read()+1);
    struct kernel_signal_wait_info out=take(36);assert(out.signal==36&&out.sender==(unsigned)absolute&&!task.group_pending);
    assert(remaining(relative)==1000&&remaining(monotonic)==3000);
    assert(!kernel_posix_timer_delete(&task,relative)&&!kernel_posix_timer_delete(&task,absolute)&&!kernel_posix_timer_delete(&task,monotonic));finish();
    init();absolute=create_timer(0,36);arm(absolute,kernel_time_realtime_ns()+100,0);
    first=kernel_posix_timer_deadline();wall_offset-=200;now_ns+=100;
    kernel_posix_timer_expire(first);assert(!task.group_pending&&remaining(absolute)==200);
    kernel_posix_timer_clock_changed();expire(now_ns+200);
    assert(take(36).signal==36&&!kernel_posix_timer_delete(&task,absolute));finish();
}
static void queued_periodic_clock_steps(void)
{
    init();int id=create_timer(0,36);arm(id,kernel_time_realtime_ns()+100,100);expire(now_ns+100);
    wall_offset-=200;kernel_posix_timer_clock_changed();
    struct kernel_signal_wait_info out=take(36);
    /* The fixed Linux common_hrtimer_rearm adds zero to initial overrun -1
     * when wall time has moved before this already queued expiration. */
    assert(out.signal==36&&(int32_t)out.uid==-1&&remaining(id)==200);
    expire(now_ns+200);out=take(36);assert(out.signal==36&&!out.uid&&remaining(id)==100);
    assert(!kernel_posix_timer_delete(&task,id));finish();
    init();id=create_timer(0,36);arm(id,kernel_time_realtime_ns()+100,100);expire(now_ns+100);
    wall_offset+=350;kernel_posix_timer_clock_changed();assert(remaining(id)==50);
    wall_offset-=600;kernel_posix_timer_clock_changed();out=take(36);
    assert(out.signal==36&&out.uid==3&&kernel_posix_timer_overrun(&task,id)==3&&remaining(id)==650);
    expire(now_ns+650);out=take(36);assert(out.signal==36&&!out.uid&&remaining(id)==100);
    assert(!kernel_posix_timer_delete(&task,id));finish();
}
static void alarm_and_tai_indexes(void)
{
    init();
    tai_offset=37000000000ULL;
    int tai=create_timer(KERNEL_CLOCK_TAI,36);
    int boot=create_timer(KERNEL_CLOCK_BOOTTIME,36);
    int alarm=create_timer(KERNEL_CLOCK_REALTIME_ALARM,36);
    int boot_alarm=create_timer(KERNEL_CLOCK_BOOTTIME_ALARM,36);
    struct kernel_posix_itimerspec setting={.value={0,1000}},old;
    assert(!kernel_posix_timer_set(&task,tai,0,&setting,&old));
    assert(!kernel_posix_timer_set(&task,alarm,0,&setting,&old));
    arm(boot,now_ns+1200,0);
    arm(boot_alarm,now_ns+1300,0);
    tai_offset-=500;
    kernel_posix_timer_tai_changed();
    assert(remaining(tai)==1500&&remaining(alarm)==1000);
    tai_offset+=2000;
    kernel_posix_timer_tai_changed();
    kernel_posix_timer_expire(riscv_time_read()+1);
    assert(take(36).sender==(unsigned)tai&&!task.group_pending);
    wall_offset+=1100;
    kernel_posix_timer_clock_changed();
    kernel_posix_timer_expire(riscv_time_read()+1);
    assert(take(36).sender==(unsigned)alarm&&!task.group_pending);
    assert(remaining(boot)==1200&&remaining(boot_alarm)==1300);
    assert(!kernel_posix_timer_delete(&task,tai));
    assert(!kernel_posix_timer_delete(&task,alarm));
    assert(!kernel_posix_timer_delete(&task,boot));
    assert(!kernel_posix_timer_delete(&task,boot_alarm));
    assert(!kernel_posix_timer_deadline());
    finish();
}
static void thread_recipient_view(void)
{
    init();task.tid=11; /* internal number is not the local recipient TID 1 */
    struct kernel_posix_event event={.notify=4,.signal=36,.tid=11};
    int32_t id;struct kernel_posix_timer *timer;
    assert(kernel_posix_timer_prepare(&task,1,&event,&id,&timer)==-KERNEL_EINVAL);
    event.tid=1;detach_recipient=1;
    assert(kernel_posix_timer_prepare(&task,1,&event,&id,&timer)==-KERNEL_EINVAL);
    assert(!detach_recipient&&!task.storage_borrows&&pid.references==1&&!count());
    pid.members[KERNEL_PID_TID]=&members[KERNEL_PID_TID];
    assert(!kernel_posix_timer_prepare(&task,1,&event,&id,&timer));kernel_posix_timer_publish(timer,1);
    arm(id,now_ns+100,0);expire(now_ns+100);
    assert(task.signal_pending&&!task.group_pending);
    struct kernel_signal_wait_info out;struct signal_pending_prepared prepared={0};
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);signal_pending_take_locked(&task,0,36,&out,&prepared);}
    signal_pending_finish(&prepared);assert(out.signal==36&&out.code==-2);
    assert(!kernel_posix_timer_delete(&task,id));finish();
}
int main(void)
{
    thread_recipient_view();retired_kernel_worker();rttime_index_only();cpu_sleep_owner();
    reservation_and_mixed();stale_and_ignored();parked_signal_selection();clear_batch_and_exec();completion_owner();completion_reset();cpu_thresholds();changed_uid_reservation();
    clock_steps();queued_periodic_clock_steps();alarm_and_tai_indexes();
    puts("POSIX native reservation, mixed FIFO, stale generation, ignore phase, completion/delete owner and clock steps passed");return 0;
}

enum kernel_heap_status kernel_heap_allocate_zeroed_nosleep(struct kernel_heap *heap,size_t count,size_t size,void **out)
{ return kernel_heap_allocate_zeroed(heap,count,size,out); }
