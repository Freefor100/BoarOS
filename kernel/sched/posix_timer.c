#include "private.h"
#include "../signal_pending.h"
#include <kernel/posix_timer.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/avl.h>
#include <kernel/time.h>
#include <arch/timer.h>
#if BOAROS_MAX_CPUS > 1
#include <arch/smp.h>
#endif
#include <string.h>

_Static_assert(sizeof(struct kernel_posix_event)==64,"Linux sigevent");
_Static_assert(sizeof(struct kernel_posix_itimerspec)==32,"Linux itimerspec64");
#define TIMER_BUCKETS 64U
struct timer_park_link {
    struct timer_park_link *next;
    struct timer_park_link **previous;
};
struct kernel_posix_timer_registry {
    struct kernel_heap *heap;
    struct kernel_posix_timer *buckets[TIMER_BUCKETS];
    uint32_t next_id,references;
    struct timer_park_link *parked;
    struct kernel_avl_node *parked_signals;
};
struct kernel_posix_timer {
    struct kernel_posix_timer *hash_next;
    struct kernel_posix_timer_registry *owner;
    struct kernel_heap *heap;
    struct kernel_uid_account *account;
    struct kernel_pid *recipient;
    struct scheduler_cpu_clock cpu;
    struct signal_pending_prepared notification;
    struct kernel_posix_event event;
    uint32_t id,references,valid,dead,charged;
    int32_t clock,overrun;
    /* A later backwards wall step must retain periods already observed by
     * gettime. Claimed notifications keep their own generation's accounting. */
    int64_t pending_overrun,claim_overrun;
    uint64_t expires,interval,generation;
    struct kernel_avl_node deadline;
    struct kernel_cpu_timer_index *cpu_index;
    struct timer_park_link park_all, park_signal;
    struct kernel_avl_node park_signal_node;
    struct timer_park_link *park_signal_first;
    uint64_t queued_generation,claim_generation,claim_expiry,claim_interval;
    struct kernel_signal_wait_info *claim_output;
    uint32_t indexed,armed,queued,busy,deferred,parked;
    enum kernel_time_domain domain, claim_domain;

};
/* Only user-visible timers have a registry owner. Internal CPU sleeps share
 * the deadline tree, but retain their own waiter and no signal reservation. */
struct kernel_posix_cpu_sleep {
    struct kernel_posix_timer timer;
    struct kernel_wait_token token;
    int completed;
};
static struct kernel_avl_node *wall_root,*tai_root,*cpu_root;
static uint32_t cpu_active;
static int cpu_target_live(struct kernel_task *task,unsigned thread)
{return task && (!task->proc_exiting || (!thread&&task->group_members>1));}
static struct kernel_task *cpu_target_locked(const struct scheduler_cpu_clock *clock)
{
    unsigned role=clock->thread?KERNEL_PID_TID:KERNEL_PID_TGID;
    struct kernel_task *task=clock->identity->members[role]?clock->identity->members[role]->task:0;
    return cpu_target_live(task,clock->thread)?task:0;
}
void scheduler_cpu_timer_update_locked(struct kernel_task *task,unsigned thread)
{
    struct kernel_cpu_timer_index *index=&task->cpu_timer_index[thread];
    /* Retired kernel workers have no userspace limits; remove their index
     * without inspecting state that only a live CPU-clock target owns. */
    int active=cpu_target_live(task,thread)&&(index->timers[0]||index->timers[1]||index->timers[2]||
        (thread&&(__atomic_load_n(&task->resource_flags,__ATOMIC_RELAXED)&KERNEL_RESOURCE_RTTIME_DUE))||
        (!thread&&(task->cpu_timers[0].expires||task->cpu_timers[1].expires||
                   task->limits->values[KERNEL_RLIMIT_CPU].current!=KERNEL_RLIM_INFINITY)));
    struct kernel_pid *identity=active?process_identity(task,thread?KERNEL_PID_TID:KERNEL_PID_TGID):0;
    uint64_t key=identity?identity->generation*2+thread:0;
    if(index->indexed&&(!active||index->node.key!=key)) {
        cpu_root=kernel_avl_remove_node(cpu_root,&index->node);index->indexed=0;
    }
    if(active&&!index->indexed) {
        index->task=task;index->thread=thread;index->node=(struct kernel_avl_node){.key=key,.height=1};
        cpu_root=kernel_avl_insert_node(cpu_root,&index->node);index->indexed=1;
    }
    __atomic_store_n(&cpu_active,cpu_root!=0,__ATOMIC_RELEASE);
}

static uint64_t wall_next;
void kernel_posix_timer_changed(void)
{
#if BOAROS_MAX_CPUS > 1
    if(kernel_cpu_current()->logical_id){kernel_cpu_notify(arch_smp_cpu(0),ARCH_IPI_DEADLINE);return;}
#endif
    kernel_scheduler_deadline_changed();
}
static struct kernel_avl_node *wall_first_locked(void)
{
    struct kernel_avl_node *node=kernel_avl_first(wall_root);
    if (tai_root) {
        struct kernel_avl_node *tai = kernel_avl_first(tai_root);
        if (!node || (int64_t)(tai->key - node->key) < 0) node = tai;
    }
    return node;
}
static void wall_publish_locked(void)
{
    struct kernel_avl_node *node = wall_first_locked();
    __atomic_store_n(&wall_next,node?node->key:0,__ATOMIC_RELEASE);
}
uint64_t kernel_posix_timer_deadline(void)
{return __atomic_load_n(&wall_next,__ATOMIC_ACQUIRE);}
static uint64_t add_time(uint64_t a,uint64_t b)
{return a>(uint64_t)INT64_MAX-b?INT64_MAX:a+b;}
static uint64_t forward_time(uint64_t expires,uint64_t interval,uint64_t now,uint64_t *forwarded)
{
    uint64_t periods=now>=expires?(now-expires)/interval+1:0;
    if(forwarded)*forwarded=periods;
    uint64_t delta=periods>(uint64_t)INT64_MAX/interval?INT64_MAX:periods*interval;
    return add_time(expires,delta);
}
static void accumulate_overrun(int64_t *overrun,uint64_t periods)
{
    if(periods>INT64_MAX||*overrun>INT64_MAX-(int64_t)periods)*overrun=INT64_MAX;
    else *overrun+=(int64_t)periods;
}
static uint64_t timer_now(struct kernel_posix_timer *t)
{return kernel_time_domain_now(t->domain);}
static struct kernel_avl_node **wall_index(enum kernel_time_domain domain)
{
    return domain == KERNEL_TIME_TAI ? &tai_root : &wall_root;
}

static struct kernel_posix_timer *signal_bucket_owner(struct kernel_avl_node *node)
{
    return (void *)((char *)node - offsetof(struct kernel_posix_timer, park_signal_node));
}

static struct kernel_avl_node **parked_signal_slot(struct kernel_posix_timer_registry *r,
    unsigned sig)
{
    struct kernel_avl_node **slot = &r->parked_signals;
    while (*slot && (*slot)->key != sig)
        slot = sig < (*slot)->key ? &(*slot)->left : &(*slot)->right;
    return slot;
}

static void park_enqueue(struct timer_park_link **first, struct timer_park_link *link)
{
    link->previous = first;
    link->next = *first;
    if (link->next) link->next->previous = &link->next;
    *first = link;
}

static void park_unlink(struct timer_park_link *link)
{
    *link->previous = link->next;
    if (link->next) link->next->previous = link->previous;
}

static void park_locked(struct kernel_posix_timer *t)
{
    if (!t->interval || t->parked) return;
    struct kernel_posix_timer_registry *r = t->owner;
    unsigned sig = (unsigned)t->event.signal;
    struct kernel_avl_node *node = *parked_signal_slot(r, sig);
    struct kernel_posix_timer *bucket = t;
    /* One already reserved timer supplies the index entry for this signal. */
    if (node) bucket = signal_bucket_owner(node);
    else {
        t->park_signal_node = (struct kernel_avl_node){.key = sig, .height = 1};
        r->parked_signals = kernel_avl_insert_node(r->parked_signals, &t->park_signal_node);
    }
    park_enqueue(&bucket->park_signal_first, &t->park_signal);
    park_enqueue(&r->parked, &t->park_all);
    t->parked = 1;
}

static void unpark_locked(struct kernel_posix_timer *t)
{
    if (!t->parked) return;
    park_unlink(&t->park_all);
    park_unlink(&t->park_signal);
    t->parked = 0;
    if (!t->park_signal_node.height) return;

    struct kernel_posix_timer_registry *r = t->owner;
    struct timer_park_link *first = t->park_signal_first;
    if (first) {
        /* Promote a parked member without altering the signal key or shape. */
        struct kernel_posix_timer *replacement =
            (void *)((char *)first - offsetof(struct kernel_posix_timer, park_signal));
        struct kernel_avl_node **slot = parked_signal_slot(r, (unsigned)t->event.signal);
        replacement->park_signal_node = t->park_signal_node;
        replacement->park_signal_first = first;
        first->previous = &replacement->park_signal_first;
        *slot = &replacement->park_signal_node;
        t->park_signal_first = NULL;
    } else {
        r->parked_signals = kernel_avl_remove_node(r->parked_signals, &t->park_signal_node);
    }
    t->park_signal_node.height = 0;
}
static void deactivate_locked(struct kernel_posix_timer *t)
{
    if(t->indexed) {
        if(t->cpu_index) {
            struct kernel_cpu_timer_index *index=t->cpu_index;
            index->timers[t->cpu.kind]=kernel_avl_remove_node(index->timers[t->cpu.kind],&t->deadline);
            t->cpu_index=0;t->indexed=0;scheduler_cpu_timer_update_locked(index->task,index->thread);
        } else {
            struct kernel_avl_node **root = wall_index(t->domain);
            *root = kernel_avl_remove_node(*root, &t->deadline);
            t->indexed = 0;
            wall_publish_locked();
        }
    }
    t->armed=0;unpark_locked(t);
}
static void insert_wall_locked(struct kernel_posix_timer *t)
{
    t->deadline = (struct kernel_avl_node){.height=1};
    enum kernel_time_status status;
    if (t->domain == KERNEL_TIME_TAI)
        status = kernel_time_deadline_from_tai(t->expires, &t->deadline.key);
    else if (t->domain == KERNEL_TIME_REALTIME)
        status = kernel_time_deadline_from_realtime(t->expires, &t->deadline.key);
    else
        status = kernel_time_deadline_from_monotonic(t->expires, &t->deadline.key);
    if (status == KERNEL_TIME_STATUS_DEADLINE_PASSED) t->deadline.key = arch_time_read() + 1;
    else if (status) __builtin_trap();
    struct kernel_avl_node **root = wall_index(t->domain);
    *root = kernel_avl_insert_node(*root, &t->deadline);
    t->armed = t->indexed = 1;
}
static void arm_locked(struct kernel_posix_timer *t)
{
    if(t->dead||t->event.notify==1||!t->expires)return;
    if(t->cpu.identity) {
        struct kernel_task *target=cpu_target_locked(&t->cpu);
        if(!target)return;
        struct kernel_cpu_timer_index *index=&target->cpu_timer_index[t->cpu.thread];
        t->deadline=(struct kernel_avl_node){.key=t->expires,.height=1};
        index->timers[t->cpu.kind]=kernel_avl_insert_node(index->timers[t->cpu.kind],&t->deadline);
        t->cpu_index=index;t->indexed=t->armed=1;
        scheduler_cpu_timer_update_locked(target,t->cpu.thread);return;
    }
    insert_wall_locked(t);
    wall_publish_locked();
}
static void snapshot_locked(struct kernel_posix_timer *t,uint64_t now,struct kernel_posix_itimerspec *out)
{
    *out=(struct kernel_posix_itimerspec){.interval={t->interval/1000000000,t->interval%1000000000}};
    uint64_t remaining=0;
    int pending=(t->queued&&t->queued_generation==t->generation)||
        (t->busy&&t->claim_generation==t->generation)||t->parked||t->deferred;
    if(t->event.notify==1||t->armed||(pending&&t->interval)) {
        if(t->interval&&!t->armed&&t->expires<=now) {
            uint64_t periods;
            t->expires=forward_time(t->expires,t->interval,now,&periods);
            if(t->busy&&t->claim_generation==t->generation) {
                t->claim_expiry=t->expires;accumulate_overrun(&t->claim_overrun,periods);
            } else accumulate_overrun(&t->pending_overrun,periods);
        }
        remaining=t->expires>now?t->expires-now:((t->event.notify!=1&&t->expires)?1:0);
    }
    out->value=(struct kernel_posix_timespec){remaining/1000000000,remaining%1000000000};
}
static void queue_locked(struct kernel_posix_timer *t,struct kernel_wait_cursor *cursor,struct kernel_task **wake,int fresh)
{
    t->armed=0;
    if(fresh)t->pending_overrun=-1;
    if(t->busy){t->deferred=1;return;}
    t->queued_generation=t->generation;
    if(t->queued)return;
    struct signal_queue_record *r=t->notification.record;
    r->info=(struct kernel_signal_wait_info){.signal=(uint32_t)t->event.signal,.code=-2,.sender=t->id,.value=t->event.value};
    int status=signal_timer_post_locked(t->recipient,t->event.notify==4,r,cursor,wake);
    if(status==1){t->references++;t->queued=1;}
    else if(status==2)park_locked(t);
}
static struct kernel_posix_timer *find_locked(struct kernel_posix_timer_registry *r,uint32_t id)
{
    for(struct kernel_posix_timer *t=r?r->buckets[id%TIMER_BUCKETS]:0;t;t=t->hash_next)
        if(t->id==id)return t;
    return 0;
}
static void unhash_locked(struct kernel_posix_timer *t)
{
    struct kernel_posix_timer **link=&t->owner->buckets[t->id%TIMER_BUCKETS];
    while(*link!=t){if(!*link)__builtin_trap();link=&(*link)->hash_next;}
    *link=t->hash_next;t->hash_next=0;t->valid=0;t->dead=1;t->generation++;deactivate_locked(t);
}
static void registry_put(struct kernel_posix_timer_registry *r)
{
    int free_it;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);if(!r->references)__builtin_trap();free_it=!--r->references;}
    if(free_it)kernel_heap_release(r->heap,r);
}
static int timer_put_locked(struct kernel_posix_timer *t)
{
    if(!t->references)__builtin_trap();
    if(--t->references)return 0;
    if(t->charged){signal_pending_unreserve_locked(t->account);t->charged=0;}
    return 1;
}
static void timer_free(struct kernel_posix_timer *t)
{
    struct kernel_posix_timer_registry *r=t->owner;
    if(t->notification.record)t->notification.record->timer=0;
    signal_pending_finish(&t->notification);
    if(t->recipient)kernel_task_identity_put(t->recipient);
    if(t->cpu.identity)kernel_task_identity_put(t->cpu.identity);
    if(t->account)kernel_uid_account_put(t->account);
    kernel_heap_release(t->heap,t);
    if(r)registry_put(r);
}
static void timer_put(struct kernel_posix_timer *t)
{
    int free_it;{KERNEL_RAW_SCOPE(g,&kernel_wait_domain);free_it=timer_put_locked(t);}
    if(free_it)timer_free(t);
}
void posix_timer_record_free(struct signal_queue_record *record)
{timer_free(record->timer);}
static void retire_record_locked(struct kernel_posix_timer *t,struct signal_pending_prepared *p)
{
    if(timer_put_locked(t)){struct signal_queue_record *r=t->notification.record;r->next=p->retired;p->retired=r;}
}
int posix_timer_record_take_locked(struct signal_queue_record *record,struct kernel_signal_wait_info *out,struct signal_pending_prepared *p)
{
    struct kernel_posix_timer *t=record->timer;t->queued=0;
    if(t->dead||t->queued_generation!=t->generation){out->signal=0;retire_record_locked(t,p);return 0;}
    if(t->busy)__builtin_trap();
    t->busy=1;t->claim_generation=t->generation;t->claim_expiry=t->expires;
    t->claim_interval=t->interval;t->claim_output=out;
    t->claim_overrun=t->pending_overrun;t->claim_domain=t->domain;
    record->next=p->completed;p->completed=record;
    return 1;
}
void posix_timer_record_clear_locked(struct signal_queue_record *record,int ignored,struct signal_pending_prepared *p)
{
    struct kernel_posix_timer *t=record->timer;t->queued=0;
    if(ignored&&!t->dead&&t->queued_generation==t->generation)park_locked(t);
    retire_record_locked(t,p);
}
void posix_timer_record_complete(struct signal_queue_record *record)
{
    struct kernel_posix_timer *t=record->timer;
    uint64_t now;int alive=1;
    if(t->cpu.identity) {
        struct kernel_task_usage usage;
        alive=!scheduler_cpu_clock_sample(&t->cpu,&usage);
        now=alive?usage.user_ns+(t->cpu.kind==1?0:usage.kernel_ns):0;
    } else now=kernel_time_domain_now(t->claim_domain);
    struct kernel_wait_cursor cursor={0};struct kernel_task *wake=0;
    int free_it;
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);uint64_t periods=0,next=0;
        int over=0;
        if(alive&&t->claim_interval) {
            next=forward_time(t->claim_expiry,t->claim_interval,now,&periods);
            accumulate_overrun(&t->claim_overrun,periods);
            over=t->claim_overrun>INT32_MAX?INT32_MAX:(int)t->claim_overrun;
        }
        t->claim_output->uid=(uint32_t)over;t->claim_output=0;t->busy=0;
        if(!t->dead&&t->claim_generation==t->generation){t->overrun=over;t->expires=next;if(next)arm_locked(t);}
        if(!t->dead&&t->deferred){t->deferred=0;queue_locked(t,&cursor,&wake,0);}
        free_it=timer_put_locked(t);
    }
    if(cursor.queue)kernel_wait_cursor_wake(&cursor,1);
    if(wake){signal_timer_notify(wake,(unsigned)t->event.signal);scheduler_task_put(wake);}
    kernel_posix_timer_changed();if(free_it)timer_free(t);
}
static struct kernel_posix_timer *timer_get(struct kernel_task *caller,int32_t id)
{
    KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
    struct kernel_posix_timer *t=find_locked(caller->group_leader->posix_timers,(uint32_t)id);
    if(!t||!t->valid)return 0;
    if(t->references==UINT32_MAX)__builtin_trap();
    t->references++;return t;
}
int kernel_posix_timer_prepare(struct kernel_task *caller,int32_t clock,
    const struct kernel_posix_event *event,int32_t *id,struct kernel_posix_timer **out)
{
    struct kernel_heap *heap=caller->files.heap;
    struct kernel_posix_timer *t=0;
    if (clock >= 4 && clock <= 6) return -KERNEL_EOPNOTSUPP;
    if (clock > KERNEL_CLOCK_BOOTTIME_ALARM && clock != KERNEL_CLOCK_TAI)
        return -KERNEL_EINVAL;
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(heap,1,sizeof(*t),(void **)&t);
    if(allocation==KERNEL_HEAP_STATUS_EMPTY)return -KERNEL_EAGAIN;
    if(allocation)__builtin_trap();
    t->heap=heap;t->references=1;t->clock=clock;t->generation=1;
    if(clock<0||clock==2||clock==3) {
        int error=scheduler_cpu_clock_resolve(caller,clock,1,&t->cpu);
        if(error){timer_put(t);return error;}
    }
    struct kernel_posix_timer_registry *candidate=0;int need_registry;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);need_registry=!caller->group_leader->posix_timers;}
    if(need_registry) {
        candidate=0;
        allocation=kernel_heap_allocate_zeroed(heap,1,sizeof(*candidate),(void **)&candidate);
        if(allocation==KERNEL_HEAP_STATUS_EMPTY){timer_put(t);return -KERNEL_EAGAIN;}
        if(allocation)__builtin_trap();
        candidate->heap=heap;candidate->references=1;
    }
    int error=0;SCHEDULER_TASK_BORROW(target,0);
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        struct kernel_task *group=caller->group_leader;
        struct kernel_posix_timer_registry *r=group->posix_timers;
        if(!r){r=candidate;candidate=0;group->posix_timers=r;}
        if(!r)__builtin_trap();
        /* 注册表保存ID分配进度，线程间发布候选时只出现一个实例。 */
        r->references++;t->owner=r;
        uint32_t first=r->next_id;
        while(find_locked(r,r->next_id)) {
            r->next_id=(r->next_id+1)&INT32_MAX;
            if(r->next_id==first){error=-KERNEL_EAGAIN;break;}
        }
        t->id=r->next_id;r->next_id=(r->next_id+1)&INT32_MAX;
        t->event=event?*event:(struct kernel_posix_event){.signal=14,.notify=0,.value=t->id};
        int notify=t->event.notify;
        if(!error && notify!=0 && notify!=1 && notify!=2 && notify!=4)error=-KERNEL_EINVAL;
        if(!error && notify!=1 && (t->event.signal<=0 || (unsigned)t->event.signal>KERNEL_SIGNAL_COUNT))error=-KERNEL_EINVAL;
        if(!error) {
            target=notify==4?process_find_identity_in(t->event.tid,KERNEL_PID_TID,process_pid_active(caller)):group;
            if(!target || target->group_leader!=group) {target=0;error=-KERNEL_EINVAL;}
            else {
                scheduler_task_get_locked(target);
                t->recipient=process_identity(target,notify==4?KERNEL_PID_TID:KERNEL_PID_TGID);
                kernel_pid_get(t->recipient);
            }
        }
    }
    if(candidate)kernel_heap_release(heap,candidate);
    if(error){timer_put(t);return error;}
    signal_pending_prepare_record(heap,&t->notification);
    if(t->event.notify!=1)signal_pending_prepare_queue(target,t->event.notify!=4,heap,&t->notification);
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        struct kernel_signal_pending_state *pending=t->event.notify==4?&target->signal_queue:&target->group_queue;
        int target_exited=t->event.notify==4&&target->proc_exiting;
        if(t->event.notify==4&&(!t->recipient->members[KERNEL_PID_TID]||t->recipient->members[KERNEL_PID_TID]->task!=target))error=-KERNEL_EINVAL;
        else if(!t->notification.record || (t->event.notify!=1&&!target_exited&&!pending->queue&&!t->notification.index))error=-KERNEL_EAGAIN;
        else error=signal_pending_reserve_locked(caller,&t->account);
        if(!error) {
            t->charged=1;t->notification.record->timer=t;
            if(t->event.notify!=1&&!target_exited&&!pending->queue)signal_pending_install_index_locked(target,t->event.notify!=4,&t->notification);
            t->hash_next=t->owner->buckets[t->id%TIMER_BUCKETS];t->owner->buckets[t->id%TIMER_BUCKETS]=t;
            t->references++; /* private creator plus the not-yet-valid namespace entry */
        }
    }
    if(error){timer_put(t);return error;}
    struct signal_pending_prepared unused={.index=t->notification.index};t->notification.index=0;
    signal_pending_finish(&unused);
    *out=t;*id=(int32_t)t->id;return 0;
}
void kernel_posix_timer_publish(struct kernel_posix_timer *t,int success)
{
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);if(success)t->valid=1;else unhash_locked(t);}
    if(!success)timer_put(t);
    timer_put(t);
}
int kernel_posix_timer_delete(struct kernel_task *caller,int32_t id)
{
    struct kernel_posix_timer *t=timer_get(caller,id);if(!t)return -KERNEL_EINVAL;
    int removed=0;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);if(t->valid){unhash_locked(t);removed=1;}}
    if(removed)timer_put(t);
    timer_put(t);kernel_posix_timer_changed();return removed?0:-KERNEL_EINVAL;
}
/* CPU snapshots acquire the scheduler domain internally. The setting and
 * identity role are checked again before publishing a sampled result. */
static int sample_timer(struct kernel_posix_timer *t,enum kernel_time_domain domain,uint64_t *now)
{
    if(!t->cpu.identity){*now=kernel_time_domain_now(domain);return 0;}
    struct kernel_task_usage usage;int error=scheduler_cpu_clock_sample(&t->cpu,&usage);
    if(!error)*now=usage.user_ns+(t->cpu.kind==1?0:usage.kernel_ns);
    return error;
}
int kernel_posix_timer_get(struct kernel_task *caller,int32_t id,struct kernel_posix_itimerspec *out)
{
    struct kernel_posix_timer *t=timer_get(caller,id);if(!t)return -KERNEL_EINVAL;
    int error=0;
    for(;;) {
        uint64_t generation,now=0;enum kernel_time_domain domain;
        {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);generation=t->generation;domain=t->domain;}
        int gone=sample_timer(t,domain,&now);
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        if(!t->valid){error=-KERNEL_EINVAL;break;}
        if(generation!=t->generation)continue;
        if(gone||(t->cpu.identity&&!cpu_target_locked(&t->cpu)))*out=(struct kernel_posix_itimerspec){0};
        else snapshot_locked(t,now,out);
        break;
    }
    timer_put(t);return error;
}
int kernel_posix_timer_overrun(struct kernel_task *caller,int32_t id)
{
    struct kernel_posix_timer *t=timer_get(caller,id);if(!t)return -KERNEL_EINVAL;
    int result;{KERNEL_RAW_SCOPE(g,&kernel_wait_domain);result=t->valid?t->overrun:-KERNEL_EINVAL;}
    timer_put(t);return result;
}
int kernel_posix_timer_set(struct kernel_task *caller,int32_t id,int flags,
    const struct kernel_posix_itimerspec *in,struct kernel_posix_itimerspec *old)
{
    if(in->value.seconds<0||in->interval.seconds<0||
        (uint64_t)in->value.nanoseconds>=1000000000||(uint64_t)in->interval.nanoseconds>=1000000000)
        return -KERNEL_EINVAL;
    struct kernel_posix_timer *t=timer_get(caller,id);if(!t)return -KERNEL_EINVAL;

    uint64_t value=in->value.seconds>INT64_MAX/1000000000?INT64_MAX:add_time((uint64_t)in->value.seconds*1000000000,(uint64_t)in->value.nanoseconds);
    uint64_t interval=in->interval.seconds>INT64_MAX/1000000000?INT64_MAX:add_time((uint64_t)in->interval.seconds*1000000000,(uint64_t)in->interval.nanoseconds);
    int error=0;
    for(;;) {
        uint64_t generation,now=0;enum kernel_time_domain domain;
        {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);generation=t->generation;domain=t->domain;}
        int gone=sample_timer(t,domain,&now);
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        if(!t->valid){error=-KERNEL_EINVAL;break;}
        if(generation!=t->generation)continue;
        if(gone||(t->cpu.identity&&!cpu_target_locked(&t->cpu))){error=-KERNEL_ESRCH;break;}
        snapshot_locked(t,now,old);deactivate_locked(t);t->generation++;t->deferred=0;t->overrun=0;
        t->interval=value?interval:0;t->pending_overrun=-1;
        if(value){
            t->domain=kernel_time_timer_domain(t->clock, flags & 1);
            if(!t->cpu.identity)now=timer_now(t);
            t->expires=(flags&1)?value:add_time(now,value);arm_locked(t);
        }
        else if(t->event.notify!=1||t->cpu.identity)t->expires=0;
        break;
    }
    timer_put(t);kernel_posix_timer_changed();return error;
}
static void notify(struct kernel_wait_cursor *cursor,struct kernel_task *wake,unsigned sig)
{
    if(cursor->queue)kernel_wait_cursor_wake(cursor,1);
    if(wake){signal_timer_notify(wake,sig);scheduler_task_put(wake);}
}
void scheduler_cpu_timer_expire(void)
{
    if(!__atomic_load_n(&cpu_active,__ATOMIC_ACQUIRE))return;
    uint64_t last=0,maximum;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);struct kernel_avl_node *node=kernel_avl_last(cpu_root);if(!node)return;maximum=node->key;}
    for(;;) {
        struct scheduler_cpu_clock clock={0};SCHEDULER_TASK_BORROW(target,0);
        struct kernel_cpu_timer_index *index;int sample_clock;
        {
            KERNEL_RAW_SCOPE(g,&kernel_wait_domain);struct kernel_avl_node *node=kernel_avl_after(cpu_root,last);
            if(!node||node->key>maximum)break;
            last=node->key;index=(void *)((char *)node- offsetof(struct kernel_cpu_timer_index,node));
            target=index->task;scheduler_task_get_locked(target);
            clock=(struct scheduler_cpu_clock){.identity=process_identity(target,index->thread?KERNEL_PID_TID:KERNEL_PID_TGID),.thread=index->thread};
            kernel_pid_get(clock.identity);
            sample_clock=!index->thread||index->timers[0]||index->timers[1]||index->timers[2];
        }
        struct kernel_task_usage usage={0};
        int error=sample_clock?scheduler_cpu_clock_sample(&clock,&usage):0;unsigned fired=0;
        {
            KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
            if(!error&&index->indexed&&index->node.key==last&&cpu_target_locked(&clock)==target)
                fired=clock.thread?scheduler_rt_limit_check_locked(target):
                    signal_cpu_timer_check_locked(target,&usage);
        }
        signal_cpu_timer_notify(target,fired);
        for(;;) {
            struct kernel_posix_timer *timer=0;struct kernel_wait_cursor cursor={0};struct kernel_task *wake=0;
            {
                KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
                if(error||!index->indexed||index->node.key!=last||cpu_target_locked(&clock)!=target)break;
                for(unsigned kind=0;kind<3;kind++) {
                    struct kernel_avl_node *node=kernel_avl_first(index->timers[kind]);
                    uint64_t sample=usage.user_ns+(kind==1?0:usage.kernel_ns);
                    if(node&&node->key<=sample){timer=(void *)((char *)node- offsetof(struct kernel_posix_timer,deadline));break;}
                }
                if(!timer)break;
                if(!timer->owner) {
                    struct kernel_posix_cpu_sleep *sleep=(void *)timer;
                    deactivate_locked(timer);sleep->completed=1;
                    kernel_wait_notify_locked(&sleep->token,KERNEL_WAIT_WOKEN);
                    continue;
                }
                timer->references++;deactivate_locked(timer);queue_locked(timer,&cursor,&wake,1);
            }
            notify(&cursor,wake,(unsigned)timer->event.signal);timer_put(timer);
        }
        kernel_task_identity_put(clock.identity);
    }
}
static void cpu_target_exit(struct kernel_task *task,unsigned thread)
{
    for(;;) {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        if(cpu_target_live(task,thread))break;
        struct kernel_cpu_timer_index *index=&task->cpu_timer_index[thread];unsigned removed=0;
        if (!index->indexed && !index->timers[0] && !index->timers[1] && !index->timers[2])
            break;
        for(unsigned kind=0;kind<3&&removed<16;kind++) {
            struct kernel_avl_node *node;
            while(removed<16&&(node=kernel_avl_first(index->timers[kind]))) {
                struct kernel_posix_timer *t=(void *)((char *)node- offsetof(struct kernel_posix_timer,deadline));
                deactivate_locked(t);removed++;
            }
        }
        scheduler_cpu_timer_update_locked(task,thread);
        if(removed<16)break;
    }
}
void kernel_posix_cpu_target_exit(struct kernel_task *task)
{
    cpu_target_exit(task,1);
    cpu_target_exit(task,0);
}
void kernel_posix_timer_expire(uint64_t now)
{
    for(;;) {
        struct kernel_posix_timer *t;struct kernel_wait_cursor cursor={0};struct kernel_task *wake=0;
        {
            KERNEL_RAW_SCOPE(g,&kernel_wait_domain);struct kernel_avl_node *node=wall_first_locked();
            if(!node||(int64_t)(now-node->key)<0)break;
            t=(void *)((char *)node- offsetof(struct kernel_posix_timer,deadline));
            if(timer_now(t)<t->expires) {
                deactivate_locked(t);arm_locked(t);continue;
            }
            t->references++;deactivate_locked(t);queue_locked(t,&cursor,&wake,1);
        }
        if(cursor.queue)kernel_wait_cursor_wake(&cursor,1);
        if(wake){signal_timer_notify(wake,(unsigned)t->event.signal);scheduler_task_put(wake);}
        timer_put(t);
    }
}
static void wall_reindex_nodes_locked(struct kernel_avl_node *node)
{
    if(!node)return;
    struct kernel_avl_node *left=node->left,*right=node->right;
    wall_reindex_nodes_locked(left);wall_reindex_nodes_locked(right);
    struct kernel_posix_timer *t=(void *)((char *)node- offsetof(struct kernel_posix_timer,deadline));
    insert_wall_locked(t);
}
static void reindex_wall_timers(int tai_only)
{
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        if (!tai_only) {
            struct kernel_avl_node *old=wall_root;
            wall_root=0;
            wall_reindex_nodes_locked(old);
        }
        struct kernel_avl_node *old=tai_root;
        tai_root=0;
        wall_reindex_nodes_locked(old);
        wall_publish_locked();
    }
    kernel_posix_timer_expire(arch_time_read());kernel_posix_timer_changed();
}
void kernel_posix_timer_clock_changed(void)
{
    reindex_wall_timers(0);
}
void kernel_posix_timer_tai_changed(void)
{
    reindex_wall_timers(1);
}

static struct kernel_posix_timer *parked_deliverable_locked(
    struct kernel_posix_timer_registry *r, unsigned sig)
{
    struct timer_park_link *link = r->parked;
    size_t offset = offsetof(struct kernel_posix_timer, park_all);
    if (sig) {
        struct kernel_avl_node *node = *parked_signal_slot(r, sig);
        if (!node) return NULL;
        link = signal_bucket_owner(node)->park_signal_first;
        offset = offsetof(struct kernel_posix_timer, park_signal);
    }
    for (; link; link = link->next) {
        struct kernel_posix_timer *t = (void *)((char *)link - offset);
        if (!signal_timer_disposition_ignored_locked(t->recipient, t->event.notify == 4,
                                                     (unsigned)t->event.signal))
            return t;
    }
    return NULL;
}

void kernel_posix_timer_unignore(struct kernel_task *task,unsigned sig)
{
    for(;;) {
        struct kernel_posix_timer *t=0;struct kernel_wait_cursor cursor={0};struct kernel_task *wake=0;
        {
            KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
            struct kernel_posix_timer_registry *r=task->group_leader->posix_timers;
            t = r ? parked_deliverable_locked(r, sig) : NULL;
            if(!t)break;
            t->references++;unpark_locked(t);queue_locked(t,&cursor,&wake,0);
        }
        if(cursor.queue)kernel_wait_cursor_wake(&cursor,1);
        if(wake){signal_timer_notify(wake,(unsigned)t->event.signal);scheduler_task_put(wake);}
        timer_put(t);
    }
}

void kernel_posix_timers_exec(struct kernel_task *task)
{
    struct kernel_posix_timer_registry *r;
    {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);r=task->group_leader->posix_timers;task->group_leader->posix_timers=0;}
    if(!r)return;
    for(unsigned i=0;i<TIMER_BUCKETS;i++)for(;;) {
        struct kernel_posix_timer *t;
        {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);t=r->buckets[i];if(t)unhash_locked(t);}
        if(!t)break;
        timer_put(t);
    }
    registry_put(r);kernel_posix_timer_changed();
}
void kernel_posix_timers_exit(struct kernel_task *task)
{
    /* The thread target was closed before publication. Only the process
     * clock can have survived an earlier exit of its group leader. */
    if(task->group_leader==task && task->group_members<=1) {
        cpu_target_exit(task,0);
        kernel_posix_timers_exec(task);
    }
}
void kernel_posix_timers_adopt_locked(struct kernel_task *to,struct kernel_task *from)
{
    if(to->posix_timers)__builtin_trap();
    to->posix_timers=from->posix_timers;from->posix_timers=0;
    struct kernel_cpu_timer_index *old=&from->cpu_timer_index[0],*next=&to->cpu_timer_index[0];
    if(next->timers[0]||next->timers[1]||next->timers[2])__builtin_trap();
    if(old->indexed){cpu_root=kernel_avl_remove_node(cpu_root,&old->node);old->indexed=0;}
    for(unsigned kind=0;kind<3;kind++) {
        /* Each threshold must point at the new container before the old
         * leader can be reaped. The retained TGID identity stays unchanged. */
        next->timers[kind]=old->timers[kind];old->timers[kind]=0;
        struct kernel_avl_node *stack[64],*node=next->timers[kind];unsigned n=0;
        while(node||n){while(node){if(n==64)__builtin_trap();stack[n++]=node;node=node->left;}
            node=stack[--n];struct kernel_posix_timer *t=(void *)((char *)node- offsetof(struct kernel_posix_timer,deadline));
            t->cpu_index=next;node=node->right;}
    }
    scheduler_cpu_timer_update_locked(to,0);
}

/* The caller owns the wait object until its task is no longer executable.
 * Expiry only accesses it under the same domain used by cancellation. */
void kernel_posix_cpu_sleep_abort(struct kernel_task *task)
{
    struct kernel_posix_cpu_sleep *sleep;
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        sleep=task->cpu_sleep;
        if(!sleep)return;
        task->cpu_sleep=0;deactivate_locked(&sleep->timer);
    }
    timer_put(&sleep->timer);
}
int kernel_posix_cpu_sleep(struct kernel_task *caller,int32_t clock,int absolute,
    uint64_t value,uint64_t *deadline,uint64_t *remaining)
{
    struct scheduler_cpu_clock target={0};
    int error=scheduler_cpu_clock_resolve(caller,clock,1,&target);
    if(error)return error;
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        if(target.thread&&target.identity==process_identity(caller,KERNEL_PID_TID))error=-KERNEL_EINVAL;
    }
    struct kernel_task_usage usage;
    if(!error)error=scheduler_cpu_clock_sample(&target,&usage);
    if(error){kernel_task_identity_put(target.identity);return error;}
    uint64_t now=usage.user_ns+(target.kind==1?0:usage.kernel_ns);
    *deadline=absolute?value:add_time(now,value);*remaining=0;
    if(*deadline<=now){kernel_task_identity_put(target.identity);return 0;}
    struct kernel_posix_cpu_sleep *sleep=0;
    enum kernel_heap_status allocation=kernel_heap_allocate_zeroed(caller->files.heap,1,sizeof(*sleep),(void **)&sleep);
    if(allocation==KERNEL_HEAP_STATUS_EMPTY){kernel_task_identity_put(target.identity);return -KERNEL_ENOMEM;}
    if(allocation)__builtin_trap();
    sleep->timer=(struct kernel_posix_timer){.heap=caller->files.heap,.references=1,
        .cpu=target,.clock=clock,.expires=*deadline};
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        if(!cpu_target_locked(&target))error=-KERNEL_ESRCH;
        else {
            if(caller->cpu_sleep)__builtin_trap();
            if(kernel_wait_prepare(0,0,1,&sleep->token))__builtin_trap();
            caller->cpu_sleep=sleep;arm_locked(&sleep->timer);
        }
    }
    if(error){timer_put(&sleep->timer);return error;}
    kernel_posix_timer_changed();
    enum kernel_wait_wake_reason reason;
    if(kernel_wait_park(&sleep->token,&reason))__builtin_trap();
    int completed;
    {
        KERNEL_RAW_SCOPE(g,&kernel_wait_domain);
        completed=sleep->completed;deactivate_locked(&sleep->timer);caller->cpu_sleep=0;
    }
    if(kernel_wait_finish(&sleep->token))__builtin_trap();
    if(!completed) {
        /* A dead target detaches its deadline without completing the wait.
         * Linux retains the original request when cancellation cannot sample
         * that identity; a signal still interrupts, rather than reporting expiry. */
        *remaining=value;
        int alive;
        {KERNEL_RAW_SCOPE(g,&kernel_wait_domain);alive=cpu_target_locked(&target)!=0;}
        if(alive&&!scheduler_cpu_clock_sample(&target,&usage)) {
            now=usage.user_ns+(target.kind==1?0:usage.kernel_ns);
            *remaining=*deadline>now?*deadline-now:0;
        }
        error=*remaining?-KERNEL_ERESTARTSYS:0;
    }
    timer_put(&sleep->timer);return error;
}
