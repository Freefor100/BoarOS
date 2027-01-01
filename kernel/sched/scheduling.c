#include <kernel/bpf.h>
#include <kernel/credentials.h>
#include <kernel/posix_timer.h>
#include "private.h"
#include <kernel/event_fd.h>
#include <kernel/tty_task.h>
#include <arch/timer.h>
#include <arch/smp.h>
#include <kernel/errno.h>
#include <kernel/irq.h>
#include <kernel/time.h>
#include <kernel/tick.h>
#include "../../fs/cgroup_internal.h"
#if !defined(__riscv) && !defined(__loongarch__) && !defined(__aarch64__)
#pragma weak kernel_cgroup_cpu_throttled
#pragma weak kernel_cgroup_cpu_delay
#pragma weak kernel_cgroup_cpu_compare
#pragma weak kernel_cgroup_cpu_pick
#endif

#define DL_BW_ONE (1U<<20)
#if BOAROS_USER_SMP
#define FAIR_BALANCE_NS UINT64_C(20000000)
#define FAIR_BALANCE_BATCH 8

static void fair_list_append(struct kernel_fair_link *head,struct kernel_fair_link *link)
{
    link->next=head;
    link->previous=head->previous;
    head->previous->next=link;
    head->previous=link;
}

static void fair_list_remove(struct kernel_fair_link *link)
{
    link->previous->next=link->next;
    link->next->previous=link->previous;
    *link=(struct kernel_fair_link){0};
}

static struct kernel_task *fair_candidate_task(struct kernel_fair_link *link)
{
    return (void *)((char *)link - offsetof(struct kernel_task,fair_candidate));
}

/* Move a nonempty prefix to the tail of the other list. The source run
 * lock covers both lists, including dequeue from a batch in progress. */
static void fair_list_move(struct kernel_fair_link *from,struct kernel_fair_link *last,
    struct kernel_fair_link *to)
{
    struct kernel_fair_link *first=from->next;
    from->next=last->next;
    from->next->previous=from;
    first->previous=to->previous;
    to->previous->next=first;
    last->next=to;
    to->previous=last;
}
#endif

static struct kernel_sched_runqueue *cpu_queue(struct kernel_cpu *cpu)
{
#if BOAROS_MAX_CPUS > 1
    return &cpu->runqueue;
#else
    (void)cpu;return &scheduler.runqueue;
#endif
}

static uint32_t dl_limit(uint64_t period,int64_t runtime)
{ return runtime<0 ? DL_BW_ONE : (uint64_t)runtime*DL_BW_ONE/period; }

static struct kernel_cpu *dl_select_home(const struct kernel_task *task,
    uint32_t mask,uint32_t bandwidth)
{
    const struct kernel_rt_configuration *rt=&scheduler.rt_configuration;
    uint32_t limit=dl_limit(rt->period_ns,rt->runtime_ns);
    struct kernel_cpu *home=NULL;
    uint32_t best=UINT32_MAX;
    for(struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next) {
#if BOAROS_USER_SMP
        if(!(mask&(1U<<cpu->logical_id)) || !kernel_cpu_online(cpu))continue;
#else
        (void)mask;
        if(cpu!=kernel_cpu_current())continue;
#endif
        uint32_t used=cpu_queue(cpu)->dl_reserved;
        if(task->sched_deadline && task->sched_deadline->home==cpu)
            used-=task->sched_deadline->reservation;
        if(used+bandwidth<=limit &&
           (used<best || (used==best && cpu==task->cpu))) {home=cpu;best=used;}
    }
    return home;
}

/* The ready node is in exactly one of the two deadline trees. Sleeping
 * tasks need no replenishment event until they become runnable again. */
static uint64_t dl_replenishment(const struct kernel_sched_deadline *dl)
{ return dl->absolute + (dl->period-dl->deadline); }

static void dl_activate(struct kernel_sched_deadline *dl,uint64_t now)
{
    if(!dl->remaining && dl->absolute && now<dl_replenishment(dl))return;
    if(!dl->remaining || (dl->dormant && (now>=dl->absolute ||
        (__uint128_t)dl->remaining*dl->deadline > (__uint128_t)(dl->absolute-now)*dl->runtime))) {
        dl->absolute=now+dl->deadline;
        dl->remaining=dl->runtime;
    }
    dl->dormant=0;
}

static void dl_enqueue(struct kernel_sched_runqueue *queue,struct kernel_task *task,uint64_t now)
{
    struct kernel_sched_deadline *dl=task->sched_deadline;
    dl_activate(dl,now);
    int runnable=dl->remaining || __atomic_load_n(&task->terminate_requested,__ATOMIC_RELAXED);
    task->ready_node.fair.key=runnable ? dl->absolute : dl_replenishment(dl);
    kernel_sched_enqueue(queue,&task->ready_node,task,
        runnable?KERNEL_SCHED_DL_READY:KERNEL_SCHED_DL_THROTTLED,0);
}

static void dl_replenish(struct kernel_sched_runqueue *queue,uint64_t now)
{
    while(queue->dl_throttled) {
        struct kernel_avl_node *first=kernel_avl_first(queue->dl_throttled);
        if(first->key>now)break;
        struct kernel_sched_node *node=(void *)first;
        struct kernel_task *task=node->owner;
        struct kernel_sched_deadline *dl=task->sched_deadline;
        uint64_t next=first->key;
        kernel_sched_dequeue(queue,node);
        dl->absolute=(now-next>=dl->period?now:next)+dl->deadline;
        dl->remaining=dl->runtime;
        dl->dormant=0;
        node->fair.key=dl->absolute;
        kernel_sched_enqueue(queue,node,task,KERNEL_SCHED_DL_READY,0);
    }
}

void scheduler_dl_exit_locked(struct kernel_task *task)
{
    struct kernel_sched_deadline *dl=task->sched_deadline;
    if(!dl->reservation)return;
    KERNEL_RUN_SET(runs);
    cpu_queue(dl->home)->dl_reserved-=dl->reservation;
    dl->reservation=0;
}

void scheduler_dl_terminate_locked(struct kernel_task *task)
{
    KERNEL_RUN_SET(runs);
    if(task->ready_node.queued && task->ready_node.priority==KERNEL_SCHED_DL_THROTTLED) {
        ready_remove_locked(task);
        ready_enqueue_locked(task,0);
    }
}

#define READY_WAIT_NS (2 * KERNEL_SCHED_WAKE_NS)

static int ready_wait_short_queue(const struct kernel_sched_runqueue *queue)
{
    /* A round of extra preemptions should fit in one ordinary quantum.
     * On a saturated queue use weighted scheduling for the whole round. */
    return !kernel_cgroup_cpu_active() && queue->count<KERNEL_SCHED_FAIR_NS/KERNEL_SCHED_WAKE_NS;
}

static int ready_wait_fair(const struct kernel_task *task)
{
    if (!task || task->idle || task->scheduling.priority) return 0;
#if BOAROS_USER_SMP
    if (task->user_service) return 0;
#endif
    return task->scheduling.policy==KERNEL_SCHED_OTHER;
}

static uint32_t fair_run_minimum(const struct kernel_sched_policy *policy)
{
    uint32_t slice=kernel_sched_fair_slice(policy);
    uint32_t minimum=KERNEL_SCHED_WAKE_NS;
#if BOAROS_MAX_CPUS == 1
    /* Let a completion owner retire the request and use the returned
     * pages. Allow a second interval only without a competing completion.
     * The configured slice and voluntary blocking still end the turn. */
    if (scheduler.runqueue.serving_read) {
        unsigned slot=policy->nice-KERNEL_SCHED_NICE_MIN;
        minimum=scheduler.runqueue.ready_read_first[slot] ? READY_WAIT_NS : 2*READY_WAIT_NS;
    }
#endif
    return slice<minimum?slice:minimum;
}

static int read_completion(const struct kernel_task *task)
{
    return BOAROS_MAX_CPUS == 1 && (task->wait.ready_flags & SCHED_READY_READ) && task->arch.user_mode;
}

/* A task belongs to one FIFO. Both heads and the virtual-runtime tree
 * share the runqueue lock; selecting a completion never scans the queue. */
static void ready_wait_append(struct kernel_sched_runqueue *queue,struct kernel_task *task)
{
    if (!ready_wait_fair(task)) return;
    int nice=task->scheduling.nice;
    struct kernel_task **first=&queue->ready_wait_first[nice-KERNEL_SCHED_NICE_MIN];
#if BOAROS_MAX_CPUS == 1
    if (read_completion(task)) {
        first=&queue->ready_read_first[nice-KERNEL_SCHED_NICE_MIN];
        kernel_cpu_current()->ready_reads++;
    }
#endif
    struct kernel_task *head=*first;
    struct kernel_task *tail=head?head->ready_wait_previous:task;
    task->ready_wait_nice=nice;
    task->ready_wait_deadline=kernel_time_raw_ns()+READY_WAIT_NS;
    task->ready_wait_next=head?head:task;
    task->ready_wait_previous=tail;
    tail->ready_wait_next=task;
    if (head) head->ready_wait_previous=task;
    else *first=task;
}

static void ready_wait_remove(struct kernel_sched_runqueue *queue,struct kernel_task *task)
{
    struct kernel_task *next=task->ready_wait_next;
    if (!next) return;
    struct kernel_task **first=&queue->ready_wait_first[task->ready_wait_nice-KERNEL_SCHED_NICE_MIN];
#if BOAROS_MAX_CPUS == 1
    if (read_completion(task)) {
        first=&queue->ready_read_first[task->ready_wait_nice-KERNEL_SCHED_NICE_MIN];
        kernel_cpu_current()->ready_reads--;
    }
#endif
    if (*first==task) *first=next==task?0:next;
    task->ready_wait_previous->ready_wait_next=next;
    next->ready_wait_previous=task->ready_wait_previous;
    task->ready_wait_next=0;
#if BOAROS_MAX_CPUS > 1
    /* This storage becomes the RT migration node if the task is boosted. */
    task->ready_wait_previous=0;
    task->ready_wait_deadline=0;
#endif
}

static int ready_wait_pending(struct kernel_sched_runqueue *queue, int nice)
{
    unsigned slot = nice - KERNEL_SCHED_NICE_MIN;
#if BOAROS_MAX_CPUS == 1
    if (queue->ready_read_first[slot]) return 1;
#endif
    return queue->ready_wait_first[slot] != NULL;
}

static struct kernel_task *ready_wait_head(struct kernel_cpu *cpu,const struct kernel_task *normal,
    int parked, int offer)
{
    if (!normal || normal->scheduling.priority || normal->scheduling.policy==KERNEL_SCHED_IDLE)
        return 0;
#if BOAROS_MAX_CPUS > 1
    if (normal->ready_cpu!=cpu) return 0;
#endif
#if BOAROS_USER_SMP
    if (cpu->user_reservations.rt_first) return 0;
#endif
    struct kernel_sched_runqueue *queue=cpu_queue(cpu);
    int short_queue=ready_wait_short_queue(queue);
    if (!short_queue && (!parked || !ready_wait_fair(normal))) return 0;
    unsigned slot=normal->scheduling.nice-KERNEL_SCHED_NICE_MIN;
    struct kernel_task *oldest=queue->ready_wait_first[slot];
#if BOAROS_MAX_CPUS == 1
    if (cpu->ready_reads) {
        struct kernel_task *read=queue->ready_read_first[slot];
        if (read) {
            uint64_t now=cpu->rt_bandwidth.last_account_ns;
            /* In ordinary decisions merge the two FIFO heads by age.
             * A voluntary block can favour a completion until a peer is
             * due. A writer offers its own turn, bounded by a full slice. */
            if (!oldest || read->ready_wait_deadline<oldest->ready_wait_deadline ||
                (short_queue && ready_wait_fair(normal) &&
                 ((parked && now<oldest->ready_wait_deadline) ||
                  (offer && now<oldest->ready_wait_deadline+KERNEL_SCHED_FAIR_NS-READY_WAIT_NS))))
                oldest=read;
        }
    }
#else
    (void)offer;
#endif
    if (!short_queue && oldest) {
        /* A blocking task is already yielding the CPU. Let a same-weight
         * peer that waited a full slice bypass recurring short sleepers. */
        uint64_t now=cpu->rt_bandwidth.last_account_ns;
        uint64_t age_floor=KERNEL_SCHED_FAIR_NS-READY_WAIT_NS;
        if (oldest->ready_wait_deadline>now || now-oldest->ready_wait_deadline<age_floor ||
            oldest->ready_node.fair.key-normal->ready_node.fair.key>KERNEL_SCHED_FAIR_NS)
            return 0;
    }
    return oldest;
}

/* At least one short execution interval separates age-driven switches when
 * several tasks are already overdue. Virtual runtime still charges all CPU time. */
static uint64_t ready_wait_delay(struct kernel_cpu *cpu,const struct kernel_task *oldest)
{
    uint64_t now=cpu->rt_bandwidth.last_account_ns;
    uint64_t delay=oldest->ready_wait_deadline>now?oldest->ready_wait_deadline-now:0;
    const struct kernel_sched_policy *running=&cpu->current->scheduling;
    uint32_t minimum=fair_run_minimum(running);
    uint32_t used=running->fair_slice_used;
    if (used<minimum && delay<minimum-used) delay=minimum-used;
    return delay;
}

static int ready_wait_preempts(struct kernel_cpu *cpu,const struct kernel_task *oldest,int offer)
{
    return oldest && ready_wait_fair(cpu->current) &&
        cpu->current->scheduling.nice==oldest->scheduling.nice &&
        ((offer && read_completion(oldest)) || !ready_wait_delay(cpu,oldest));
}

static struct kernel_task *ready_wait_pick(struct kernel_cpu *cpu,struct kernel_task *normal,
    struct kernel_task *oldest,int parked)
{
    if (!oldest || oldest==normal) return normal;
    uint64_t now=cpu->rt_bandwidth.last_account_ns;
    if (oldest->ready_wait_deadline<=now) return oldest;
    if (read_completion(oldest) && ready_wait_fair(normal)) return oldest;
    /* A park is already handing execution away. Break a near tie by ready
     * order once the older peer has waited at least that service difference. */
    if (parked && ready_wait_fair(normal)) {
        uint64_t gap=oldest->ready_node.fair.key-normal->ready_node.fair.key;
        if (gap<=KERNEL_SCHED_WAKE_NS &&
            oldest->ready_wait_deadline-now<=READY_WAIT_NS-gap) return oldest;
    }
    return normal;
}

static void fair_place(struct kernel_task *task,struct kernel_cpu *cpu)
{
    if(task->sched_deadline)return;
    struct kernel_sched_runqueue *queue=cpu_queue(cpu);
    uint64_t credit=KERNEL_SCHED_FAIR_NS;
    if (task->fair_sleep_floor) {
        uint64_t floor=task->fair_sleep_floor-1;
        uint64_t key=task->ready_node.fair.key;
        uint64_t saved=floor>key?floor-key:0;
        if (saved<credit) credit=saved;
        task->fair_sleep_floor=0;
    }
    kernel_sched_fair_place(queue,&task->ready_node,task->fair_queue,credit);
    task->fair_queue=queue;
}
static int fair_preempts(const struct kernel_task *task,const struct kernel_task *current,
    const struct kernel_sched_runqueue *queue)
{
    if(!task || !current || task->scheduling.priority || current->scheduling.priority)return 0;
    if(current->idle)return 1;
    if(current->scheduling.policy==KERNEL_SCHED_IDLE && task->scheduling.policy!=KERNEL_SCHED_IDLE)return 1;
    if(kernel_cgroup_cpu_active()) {
        int order=kernel_cgroup_cpu_compare(task,current,kernel_cgroup_cpu_number(current->cpu));
        if(order)return order<0 && current->scheduling.fair_slice_used>=KERNEL_SCHED_WAKE_NS;
    }
#if BOAROS_MAX_CPUS == 1
    if ((task->wait.ready_flags & SCHED_READY_HANDOFF) &&
        task->ready_node.fair.key <= current->ready_node.fair.key &&
        task->arch.user_mode && current->arch.user_mode &&
        ready_wait_fair(task) && ready_wait_fair(current) &&
        task->scheduling.nice == current->scheduling.nice && ready_wait_short_queue(queue))
        return 1;
#endif
    if(task->scheduling.policy!=KERNEL_SCHED_OTHER || current->ready_node.fair.key<=task->ready_node.fair.key ||
        current->ready_node.fair.key-task->ready_node.fair.key<=KERNEL_SCHED_WAKE_NS)return 0;
    /* 同档普通任务先取得一小段连续执行时间。短队列的就绪等待
     * 期限仍会推进另一方，阻塞与实际时间片耗尽照常交接。 */
    if (ready_wait_short_queue(queue) && task->scheduling.nice==current->scheduling.nice &&
        ready_wait_fair(task) && ready_wait_fair(current))
        return current->scheduling.fair_slice_used>=fair_run_minimum(&current->scheduling);
    return 1;
}

static int is_rt(const struct kernel_task *task)
{
    return task && !task->idle && (unsigned)(task->scheduling.priority-1)<99;
}

#if BOAROS_MAX_CPUS > 1
static uint32_t effective_cpu_mask(const struct kernel_task *task);
#endif

static void enqueue_task(struct kernel_sched_runqueue *queue,struct kernel_sched_node *node,
    struct kernel_task *task,int head)
{
#if BOAROS_MAX_CPUS > 1
    if (!task->scheduling.priority) node->fair_affinity=effective_cpu_mask(task);
#endif
    kernel_sched_enqueue(queue,node,task,(unsigned)task->scheduling.priority,head);
#if BOAROS_USER_SMP
    if (!node->priority) {
        node->fair_weight=kernel_sched_weight(&task->scheduling);
        queue->fair_weight+=node->fair_weight;
    }
#endif
    if(task->pi_base_priority)queue->boosted++;
}
static void dequeue_task(struct kernel_sched_runqueue *queue,struct kernel_sched_node *node)
{
    struct kernel_task *task=node->owner;
#if BOAROS_USER_SMP
    if (!node->priority) {
        if (queue->fair_weight<node->fair_weight) __builtin_trap();
        queue->fair_weight-=node->fair_weight;
    }
#endif
    if(task->pi_base_priority){if(!queue->boosted)__builtin_trap();queue->boosted--;}
    kernel_sched_dequeue(queue,node);
}
static int rt_eligible(struct kernel_cpu *cpu)
{
    if(kernel_rt_bandwidth_eligible(&cpu->rt_bandwidth))return 1;
    /* 已继承优先级的持锁者须能结束临界区；按本核就绪队列解除节流。 */
    return (cpu->current && cpu->current->pi_base_priority &&
            (cpu->current->state==KERNEL_THREAD_STATE_RUNNING || cpu->current->state==KERNEL_THREAD_STATE_READY)) ||
#if BOAROS_MAX_CPUS > 1
        cpu->runqueue.boosted
#else
        scheduler.runqueue.boosted
#endif
#if BOAROS_USER_SMP
        || cpu->user_reservations.boosted || (!cpu->logical_id && scheduler.rt_services.boosted)
#endif
        ;
}

#if BOAROS_USER_SMP
static int is_rt_service(const struct kernel_task *task)
{
    return task && task->arch.user_mode && task->user_service && is_rt(task);
}

static void reserve_user_locked(struct kernel_task *task, struct kernel_cpu *cpu)
{
    if (!task->arch.user_mode || !is_rt(task) || task->reservation_node.queued) return;
    if (task->reservation_cpu || !task->wait.on_cpu) __builtin_trap();
    task->reservation_cpu=cpu;
    /* 仅资格借用：实际内核栈仍由on_cpu/switch_finish独占交接。 */
    enqueue_task(&cpu->user_reservations,&task->reservation_node,task,0);
}
static int user_reserved_out_locked(struct kernel_cpu *cpu, const struct kernel_task *task)
{
    struct kernel_sched_node *node=kernel_sched_pick(&cpu->user_reservations,
        rt_eligible(cpu));
    return task->arch.user_mode && !task->user_service && node && node->owner!=task &&
           task->scheduling.priority<=(int)node->priority;
}

#if BOAROS_COST_DIAGNOSTICS
static void finish_service_sample_locked(struct kernel_task *task)
{
    if (!task->service_started_ticks) return;
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (cpu->logical_id) __builtin_trap();
    cpu->service_samples++;
    cpu->service_elapsed_ticks += arch_time_read()-task->service_started_ticks;
    cpu->service_running_ns += task->service_running_ns;
    task->service_started_ticks=0;
    task->service_running_ns=0;
}
#endif
#endif

#if BOAROS_MAX_CPUS > 1
static void ready_notify_rt_locked(struct kernel_cpu *source);
static void ready_rt_eligibility_locked(struct kernel_task *task);

static uint32_t effective_cpu_mask(const struct kernel_task *task)
{
#if BOAROS_USER_SMP
    if (task->arch.user_mode && task->user_service) return 1;
#endif
    if(task->sched_deadline)return 1U<<task->sched_deadline->home->logical_id;
#if BOAROS_USER_SMP
    if (task->reservation_node.queued) return 1U << task->reservation_cpu->logical_id;
#endif
    return task->cpu_mask ? task->cpu_mask : 1U;
}
#endif
#if BOAROS_USER_SMP
static uint32_t online_user_mask_locked(void)
{
    uint32_t mask=1;
    for (struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next)
        if (kernel_cpu_online(cpu)) mask |= 1U << cpu->logical_id;
    return mask;
}
#endif

void scheduler_user_reservation_release_locked(struct kernel_task *task)
{
#if BOAROS_USER_SMP
    if (!kernel_raw_lock_owned(&kernel_wait_domain) || !task)
        __builtin_trap();
    if (!task->reservation_node.queued) {
        if (task->reservation_cpu) __builtin_trap();
        return;
    }
    KERNEL_RUN_SET(runs);
    struct kernel_cpu *cpu=task->reservation_cpu;
    if (!cpu) __builtin_trap();
    dequeue_task(&cpu->user_reservations,&task->reservation_node);
    task->reservation_cpu=0;
    kernel_cpu_request_schedule(cpu);
    if (task->ready_cpu && !task->user_service && is_rt(task)) {
        ready_rt_eligibility_locked(task);
        ready_notify_rt_locked(task->ready_cpu);
    }
#else
    (void)task;
#endif
}
void scheduler_user_service_set_locked(struct kernel_task *task, int service)
{
#if BOAROS_USER_SMP
    if (!kernel_raw_lock_owned(&kernel_wait_domain) ||
        !task || !task->arch.user_mode) __builtin_trap();
    KERNEL_RUN_SET(runs);
    if (service && !task->user_service && task->wait.on_cpu)
        reserve_user_locked(task,task->cpu);
    int queued = task->ready_node.queued;
    if (queued) ready_remove_locked(task);
    task->user_service = service != 0;
    if (queued) ready_enqueue_locked(task, 0);
    else if (task->wait.on_cpu && is_rt(task)) ready_notify_rt_locked(task->cpu);
#else
    (void)task; (void)service;
#endif
}

void scheduler_user_request_locked(struct kernel_task *task)
{
#if BOAROS_USER_SMP
    if (!kernel_raw_lock_owned(&kernel_wait_domain)) __builtin_trap();
    if (!task || !task->arch.user_mode || task->retirement) return;
    __atomic_fetch_or(&task->user_return_pending, KERNEL_USER_RETURN_CPU0, __ATOMIC_RELEASE);
    if (task->wait.on_cpu) kernel_cpu_request_schedule(__atomic_load_n(&task->cpu,__ATOMIC_ACQUIRE));
#else
    (void)task;
#endif
}

void scheduler_signal_request_locked(struct kernel_task *task)
{
#if BOAROS_USER_SMP
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (!kernel_raw_lock_owned(&kernel_wait_domain)) __builtin_trap();
    if (!task || !task->arch.user_mode || task->retirement) return;
    __atomic_fetch_or(&task->user_return_pending, KERNEL_USER_RETURN_SIGNAL, __ATOMIC_RELEASE);
    if (task!=cpu->current && task->wait.on_cpu) kernel_cpu_request_schedule(__atomic_load_n(&task->cpu,__ATOMIC_ACQUIRE));
#else
    (void)task;
#endif
}

int kernel_scheduler_user_return_pending(void)
{
#if BOAROS_USER_SMP
    struct kernel_task *task=kernel_cpu_current()->current;
    return task && task->arch.user_mode &&
        __atomic_load_n(&task->user_return_pending,__ATOMIC_ACQUIRE);
#else
    return 0;
#endif
}

int kernel_scheduler_take_signal_work(void)
{
#if BOAROS_USER_SMP
    struct kernel_task *task=kernel_cpu_current()->current;
    if (!task || !(__atomic_load_n(&task->user_return_pending,__ATOMIC_ACQUIRE) & KERNEL_USER_RETURN_SIGNAL)) return 0;
    /* 先取走本批通知；消费期间的新发布留给下一次返回检查。 */
    return (__atomic_fetch_and(&task->user_return_pending,~KERNEL_USER_RETURN_SIGNAL,__ATOMIC_ACQ_REL) & KERNEL_USER_RETURN_SIGNAL)!=0;
#else
    return 0;
#endif
}

int kernel_scheduler_user_service_active(void)
{
#if BOAROS_USER_SMP
    struct kernel_cpu *cpu=kernel_cpu_current();
    return !cpu->logical_id && cpu->current && cpu->current->user_service;
#else
    return 1;
#endif
}

#if BOAROS_USER_SMP
static void account_cpu(struct kernel_cpu *, uint64_t);

/* A running fair task has no queue entry to move and no RT reservation.
 * Account the old mode and change eligibility under the same owner lock. */
static void current_service_locked(struct kernel_task *task, int service)
{
    if (task->scheduling.priority || task->sched_deadline) {
        scheduler_account_runtime_locked();
        scheduler_user_service_set_locked(task,service);
        return;
    }
    struct kernel_cpu *cpu=kernel_cpu_current();
    KERNEL_RAW_SCOPE(run,kernel_run_lock(cpu));
    account_cpu(cpu,kernel_time_raw_ns());
    if (service && cpu->logical_id) task->service_origin=cpu->logical_id;
    task->user_service=service;
}

static void enter_user_service(void)
{
    kernel_assert_can_block();
    struct kernel_io_context *io = kernel_io_context_current();
    if (io->locks || io->user_pins || io->cache_writes || io->backend_depth ||
        kernel_cpu_current()->raw_locks) __builtin_trap();
    uintptr_t irq = arch_interrupt_save();
    struct kernel_task *task = kernel_cpu_current()->current;
    if (!task || !task->arch.user_mode || !task->wait.on_cpu) __builtin_trap();
    if (!kernel_cpu_current()->logical_id && task->user_service && task->cpu_mask) {
#if BOAROS_COST_DIAGNOSTICS
        if (!task->service_started_ticks) {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            scheduler_account_runtime_locked();
            task->service_started_ticks=arch_time_read();
        }
#endif
        arch_interrupt_restore(irq);
        return;
    }
#if BOAROS_COST_DIAGNOSTICS
    uint64_t start=arch_time_read();
    unsigned remote=kernel_cpu_current()->logical_id;
#endif
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        if (!task->cpu_mask) task->cpu_mask=online_user_mask_locked();
        current_service_locked(task,1);
#if BOAROS_COST_DIAGNOSTICS
        task->service_started_ticks=arch_time_read();
#endif
    }
    if (kernel_cpu_current()->logical_id &&
        scheduler_reschedule(0, 0, 0) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    if (kernel_cpu_current()->logical_id || kernel_cpu_current()->current != task) __builtin_trap();
#if BOAROS_COST_DIAGNOSTICS
    if (remote) {
        kernel_cpu_current()->service_migrations++;
        kernel_cpu_current()->service_queue_ticks += arch_time_read()-start;
    }
#endif
    arch_interrupt_restore(irq);
}

#endif

void kernel_scheduler_enter_user_service(void)
{
    COST_SCOPE(cost,SERVICE_ENTER);
#if BOAROS_USER_SMP
    enter_user_service();
#endif
}

void kernel_scheduler_leave_user_service(void)
{
    COST_SCOPE(cost,SERVICE_RETURN);
#if BOAROS_USER_SMP
    uintptr_t irq = arch_interrupt_save();
    struct kernel_cpu *cpu = kernel_cpu_current();
    struct kernel_task *task = cpu->current;
    if (!task || !task->arch.user_mode || cpu->logical_id ||
        !task->user_service) __builtin_trap();
    int handoff = 0;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        current_service_locked(task,0);
#if BOAROS_COST_DIAGNOSTICS
        finish_service_sample_locked(task);
#endif
        /* Acquiring the scheduler domain itself disables preemption. */
        if (!guard.previous_depth && !is_rt(task) && !task->sched_deadline &&
            __atomic_load_n(&cpu->runqueue.count, __ATOMIC_RELAXED)) {
            uint32_t mask = effective_cpu_mask(task) & ~1U;
            if (mask) {
                for (struct kernel_cpu *other = scheduler.cpus; other; other = other->scheduler_next) {
                    if (other != cpu && (mask & (1U << other->logical_id)) &&
                        kernel_cpu_online(other) &&
                        !__atomic_load_n(&other->runqueue.count, __ATOMIC_RELAXED) &&
                        !kernel_cpu_schedule_requested(other) &&
                        __atomic_load_n(&other->current, __ATOMIC_ACQUIRE) == other->idle) {
                        handoff = 1;
                        break;
                    }
                }
            }
        }
    }
    /* 服务队列与用户资格是不同调度类；恢复时必须重查逻辑资格，
     * 即使没有新IPI，也不能让刚准备完的同级子任务越过FIFO owner。 */
    if (scheduler_reschedule(0,handoff,0) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
    if (kernel_cpu_current()->current != task) __builtin_trap();
    arch_interrupt_restore(irq);
#endif
}

#if BOAROS_USER_SMP
int kernel_service_scope_try_local(struct kernel_service_scope *scope)
{
    uintptr_t irq=arch_interrupt_save();
    struct kernel_cpu *cpu=kernel_cpu_current();
    if (cpu->logical_id) { arch_interrupt_restore(irq); return 0; }
    struct kernel_task *task=cpu->current;
    if (task && task->arch.user_mode && !task->user_service) {
        /* 核对CPU与发布资格之间不能抢占；这里只改调度资格，不等业务锁。 */
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        current_service_locked(task,1);
#if BOAROS_COST_DIAGNOSTICS
        task->service_started_ticks=arch_time_read();
#endif
        scope->entered=1;
    }
    arch_interrupt_restore(irq);
    return 1;
}
void kernel_service_scope_begin(struct kernel_service_scope *scope)
{
    struct kernel_task *task = kernel_cpu_current()->current;
    if (task && task->arch.user_mode && !kernel_scheduler_user_service_active()) {
        kernel_scheduler_enter_user_service();
        scope->entered = 1;
    }
}
void kernel_service_scope_end(struct kernel_service_scope *scope)
{
    if (scope->entered) kernel_scheduler_leave_user_service();
}
void kernel_scheduler_ack_user_service(void)
{
    struct kernel_task *task = kernel_task_current();
    if (!kernel_scheduler_user_service_active()) __builtin_trap();
    (void)__atomic_fetch_and(&task->user_return_pending, ~KERNEL_USER_RETURN_CPU0, __ATOMIC_ACQ_REL);
}
#endif

void scheduler_cpu_initialize(struct kernel_cpu *cpu, struct kernel_task *idle,
                              uint64_t now_ns)
{
    if (!cpu || !idle || cpu->initialized != KERNEL_CPU_INITIALIZED || cpu->idle ||
        !scheduler.rt_configuration.period_ns) __builtin_trap();
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    for (struct kernel_cpu *p = scheduler.cpus; p; p = p->scheduler_next)
        if (p == cpu || p->hardware_id == cpu->hardware_id) __builtin_trap();
    /* CPU记录在在线期常驻；私有初始化后才发布到调度域。 */
    cpu->rt_bandwidth.period_ns = scheduler.rt_configuration.period_ns;
    cpu->rt_bandwidth.runtime_ns = scheduler.rt_configuration.runtime_ns;
    cpu->rt_bandwidth.period_start_ns = cpu->rt_bandwidth.last_account_ns = now_ns;
    cpu->rt_bandwidth.consumed_ns = 0;
    cpu->idle = idle;
    idle->cpu = cpu;
    idle->idle = 1;
#if BOAROS_COST_DIAGNOSTICS
    idle->cost.wait_flags |= 128;
#endif
    cpu->scheduler_next = scheduler.cpus;
#if BOAROS_USER_SMP
    cpu->fair_candidates.next=cpu->fair_candidates.previous=&cpu->fair_candidates;
    __atomic_store_n(&scheduler.cpus,cpu,__ATOMIC_RELEASE);
#else
    scheduler.cpus = cpu;
#endif
}

static void account_cpu_interval(struct kernel_cpu *cpu, uint64_t now, bool finishing_switch)
{
#if BOAROS_COST_DIAGNOSTICS
    uint64_t cost_irq=kernel_cost_lock();
    if (cpu->cost.running) kernel_cost_account(cpu->cost.running);
    kernel_cost_unlock(cost_irq);
#endif
    if (now < cpu->rt_bandwidth.last_account_ns) __builtin_trap();
    uint64_t delta = now - cpu->rt_bandwidth.last_account_ns;
#if BOAROS_USER_SMP && BOAROS_COST_DIAGNOSTICS
    if (cpu->current && cpu->current->arch.user_mode && cpu->current->user_service &&
        cpu->current->service_started_ticks) cpu->current->service_running_ns += delta;
#endif
    if (cpu->current && !cpu->current->idle) {
        struct kernel_task *task=cpu->current;
        if (!finishing_switch)
            scheduler_fair_account(task,scheduler_cpu_execution_ns(cpu,task));
        unsigned state=task->state;
        int runnable=state==KERNEL_THREAD_STATE_RUNNING || state==KERNEL_THREAD_STATE_READY;
        struct kernel_sched_runqueue *queue=cpu_queue(cpu);
        /* Removing a sleeper can advance the virtual clock immediately.
         * Carry only the credit it already had while participating. */
        if (state==KERNEL_THREAD_STATE_BLOCKED && !task->scheduling.priority &&
            !task->fair_sleep_floor)
            task->fair_sleep_floor=queue->min_vruntime+1;
        kernel_sched_fair_advance(queue,
            runnable && !task->scheduling.priority?&task->ready_node:0);
        kernel_sched_policy_charge(&task->scheduling,delta);
    }
    kernel_rt_bandwidth_account(&cpu->rt_bandwidth, now, is_rt(cpu->current));
    if(cpu_queue(cpu)->dl_throttled)dl_replenish(cpu_queue(cpu),now);
}

static void account_cpu(struct kernel_cpu *cpu, uint64_t now)
{ account_cpu_interval(cpu, now, false); }

void scheduler_account_runtime_locked(void)
{
#if BOAROS_USER_SMP
    struct kernel_cpu *cpu=kernel_cpu_current();
    struct kernel_raw_guard guard __attribute__((cleanup(kernel_raw_scope_release)))={0};
    if (!kernel_raw_lock_owned(kernel_run_lock(cpu))) kernel_raw_lock_acquire(kernel_run_lock(cpu),&guard);
    account_cpu(cpu,kernel_time_raw_ns());
#else
    account_cpu(kernel_cpu_current(), kernel_time_raw_ns());
#endif
}

void scheduler_account_runtime(void)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    scheduler_account_runtime_locked();
}

#if BOAROS_MAX_CPUS > 1
static struct kernel_sched_runqueue *ready_queue(struct kernel_task *task,
    struct kernel_cpu *cpu)
{
#if BOAROS_USER_SMP
    if (is_rt_service(task)) {
        if (cpu->logical_id) __builtin_trap();
        return &scheduler.rt_services;
    }
#else
    (void)task;
#endif
    return &cpu->runqueue;
}

static unsigned ready_load(const struct kernel_cpu *cpu)
{
    unsigned load=cpu->runqueue.count;
#if BOAROS_USER_SMP
    if (!cpu->logical_id) load+=scheduler.rt_services.count;
#endif
    return load + (cpu->current && !cpu->current->idle);
}

static int placement_preceded(const struct kernel_task *task,
    const struct kernel_task *other)
{
    if (!other || other->idle) return 0;
#if BOAROS_USER_SMP
    if (is_rt_service(task)!=is_rt_service(other)) return is_rt_service(other);
#endif
    return other->scheduling.priority>=task->scheduling.priority;
}

static int placement_class(const struct kernel_task *task, struct kernel_cpu *cpu,
    unsigned load)
{
    /* 无预算的idle核也不能执行普通RT；PI持锁者保留解除节流的资格。 */
    if (is_rt(task) && !task->pi_base_priority && !rt_eligible(cpu)) return 3;
#if BOAROS_USER_SMP
    /* 来源保留可能让空闲核暂不能执行这个用户；仍须给全被保留的affinity排队。 */
    if (user_reserved_out_locked(cpu,task)) return 3;
#endif
    /* idle只说明旧任务已离开；已排队的高优先级工作仍会先取得这个CPU。 */
    if (placement_preceded(task,cpu->current)) return 2;
    int eligible=rt_eligible(cpu) || task->pi_base_priority;
    struct kernel_sched_node *queued=kernel_sched_pick(&cpu->runqueue,eligible);
    if (queued && placement_preceded(task,queued->owner)) return 2;
#if BOAROS_USER_SMP
    if (!cpu->logical_id) {
        queued=kernel_sched_pick(&scheduler.rt_services,eligible);
        if (queued && placement_preceded(task,queued->owner)) return 2;
    }
#endif
    return load ? 1 : 0;
}

static int placement_tie(const struct kernel_task *task, struct kernel_cpu *candidate,
    struct kernel_cpu *previous)
{
    if ((candidate==task->cpu)!=(previous==task->cpu)) return candidate==task->cpu;
    struct kernel_cpu *caller=kernel_cpu_current();
    if ((candidate==caller)!=(previous==caller)) return candidate==caller;
    return candidate->logical_id<previous->logical_id;
}

static struct kernel_cpu *ready_place_locked(struct kernel_task *task, int flags)
{
    uint32_t mask=effective_cpu_mask(task);
    /* yield/片尾在实际换栈后回到原队列；资格改变时才重新放置。 */
    if ((flags&SCHED_READY_LOCAL) && task->cpu &&
        (mask&(1U<<task->cpu->logical_id))) return task->cpu;
    /* 唯一合法目标没有负载选择；沿最后执行者直接定位，仍保留RT排队规则。 */
    if (task->cpu && mask==(1U<<task->cpu->logical_id)) return task->cpu;
    struct kernel_cpu *caller=kernel_cpu_current();
    if (mask==(1U<<caller->logical_id)) return caller;
    struct kernel_cpu *best=0;
    unsigned best_load=0;
    int best_class=0;
    for (struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next) {
        if (!(mask&(1U<<cpu->logical_id))) continue;
        if (!(mask&(mask-1U))) return cpu;
        unsigned load=ready_load(cpu);
        int kind=placement_class(task,cpu,load);
        if (!best || kind<best_class || (kind==best_class &&
            (load<best_load || (load==best_load && placement_tie(task,cpu,best))))) {
            best=cpu; best_load=load; best_class=kind;
        }
    }
    if (!best) __builtin_trap();
    return best;
}

static int ready_allowed_on(struct kernel_cpu *cpu, struct kernel_task *task)
{
    if (!(effective_cpu_mask(task)&(1U<<cpu->logical_id))) return 0;
    if (is_rt(task) && !task->pi_base_priority && !rt_eligible(cpu)) return 0;
#if BOAROS_USER_SMP
    if (user_reserved_out_locked(cpu,task)) return 0;
#endif
    if(kernel_cgroup_cpu_active() && kernel_cgroup_cpu_throttled(task,kernel_time_raw_ns()))return 0;
    return 1;
}

/* High priority sorts first. Earlier FIFO insertion sorts first within
 * a priority, including explicit head insertion after preemption. */
#define RT_ORDER_BITS 57U
#define RT_ORDER_MIDDLE (UINT64_C(1) << (RT_ORDER_BITS - 1))

static void rt_index_order(struct kernel_sched_runqueue *queue,
    struct kernel_sched_rt_candidate *entry,unsigned priority,int head)
{
    uint64_t sequence=++queue->rt_sequence;
    if (sequence>=RT_ORDER_MIDDLE) __builtin_trap();
    entry->node.key=((100U-(uint64_t)priority)<<RT_ORDER_BITS) |
        (head?RT_ORDER_MIDDLE-sequence:RT_ORDER_MIDDLE+sequence);
}

static uint32_t rt_subtree_mask(const struct kernel_avl_node *node)
{
    return node?((const struct kernel_sched_rt_candidate *)node)->subtree_eligibility:0;
}

static void rt_update_mask(struct kernel_avl_node *node)
{
    struct kernel_sched_rt_candidate *entry=(void *)node;
    entry->subtree_eligibility=entry->eligibility |
        rt_subtree_mask(node->left) | rt_subtree_mask(node->right);
}

static void rt_index_set(struct kernel_sched_runqueue *queue,
    struct kernel_sched_rt_candidate *entry,uint32_t eligibility)
{
    if (entry->eligibility)
        queue->rt_remote=kernel_avl_remove_node_augmented(queue->rt_remote,&entry->node,rt_update_mask);
    entry->eligibility=eligibility;
    entry->node.left=entry->node.right=0;
    if (eligibility) {
        entry->node.height=1;
        entry->subtree_eligibility=eligibility;
        queue->rt_remote=kernel_avl_insert_node_augmented(queue->rt_remote,&entry->node,rt_update_mask);
    }
}

/* Follow the lower-bound path. At each step a matching node or a
 * matching right subtree can replace the previous, later fallback.
 * After following the bound, the fallback subtree needs only a
 * leftmost-match descent. Neither walk needs to inspect its peers. */
static struct kernel_avl_node *rt_find(struct kernel_avl_node *node,uint64_t first,uint32_t mask)
{
    struct kernel_avl_node *best=0,*suffix=0;
    while (rt_subtree_mask(node)&mask) {
        if (node->key<first) {
            node=node->right;
            continue;
        }
        const struct kernel_sched_rt_candidate *entry=(const void *)node;
        if (entry->eligibility&mask) {
            best=node;
            suffix=0;
        } else if (rt_subtree_mask(node->right)&mask) {
            best=0;
            suffix=node->right;
        }
        node=node->left;
    }
    while (suffix) {
        const struct kernel_sched_rt_candidate *entry=(const void *)suffix;
        if (rt_subtree_mask(suffix->left)&mask) suffix=suffix->left;
        else if (entry->eligibility&mask) return suffix;
        else suffix=suffix->right;
    }
    return best;
}

static struct kernel_sched_rt_candidate *rt_index_pick(const struct kernel_sched_runqueue *queue,
    uint64_t first,unsigned minimum,uint32_t mask)
{
    struct kernel_avl_node *node=rt_find(queue->rt_remote,first,mask);
    uint64_t end=(100U-(uint64_t)minimum)<<RT_ORDER_BITS;
    return node && node->key<end ? (void *)node : 0;
}

/* Eligibility bit sets, one bit per CPU in each eight-bit lane. The
 * reservation threshold applies only to users; throttling may admit PI. */
#define RT_REMOTE_KERNEL 8
#define RT_REMOTE_PI 16

static void ready_rt_index_locked(struct kernel_task *task,uint32_t eligibility)
{
    if (task->rt_candidate.eligibility==eligibility) return;
    struct kernel_cpu *source=task->ready_cpu;
#if BOAROS_USER_SMP
    uint32_t old_mask=task->rt_candidate.eligibility&0xffU,new_mask=eligibility&0xffU;
    uint32_t changed=old_mask^new_mask;
    for (struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next) {
        uint32_t bit=1U<<cpu->logical_id;
        if (!(changed&bit)) continue;
        if (new_mask&bit) {
            if (cpu->remote_rt_ready==UINT32_MAX) __builtin_trap();
            cpu->remote_rt_ready++;
        } else {
            if (!cpu->remote_rt_ready) __builtin_trap();
            cpu->remote_rt_ready--;
        }
    }
#endif
    rt_index_set(&source->runqueue,&task->rt_candidate,eligibility);
}

static void ready_rt_eligibility_locked(struct kernel_task *task)
{
    uint32_t mask=effective_cpu_mask(task)&~(1U<<task->ready_cpu->logical_id);
    uint32_t eligibility=mask;
#if BOAROS_USER_SMP
    if (!task->arch.user_mode) eligibility|=mask<<RT_REMOTE_KERNEL;
#endif
    if (task->pi_base_priority) eligibility|=eligibility<<RT_REMOTE_PI;
    ready_rt_index_locked(task,eligibility);
}

static struct kernel_task *ready_rt_on(struct kernel_cpu *target,struct kernel_cpu *source,
    unsigned minimum,uint64_t first)
{
    if (!source->runqueue.rt_remote) return 0;
    int eligible=rt_eligible(target);
    uint32_t mask=1U<<target->logical_id;
    if (!eligible) mask<<=RT_REMOTE_PI;
    struct kernel_sched_rt_candidate *best;
#if BOAROS_USER_SMP
    struct kernel_sched_node *reserved=kernel_sched_pick(&target->user_reservations,eligible);
    if (reserved && reserved->priority>minimum) {
        /* An RT user reservation fixes its owner to this CPU while queued
         * for user execution, so the same owner cannot be a remote rival. */
        best=rt_index_pick(&source->runqueue,first,reserved->priority,mask);
        if (!best) best=rt_index_pick(&source->runqueue,first,minimum,mask<<RT_REMOTE_KERNEL);
    } else
#endif
        best=rt_index_pick(&source->runqueue,first,minimum,mask);
    if (!best) return 0;
    struct kernel_task *task=(void *)((char *)best - offsetof(struct kernel_task,rt_candidate));
    if (task->wait.on_cpu || task->ready_cpu!=source || !ready_allowed_on(target,task))
        __builtin_trap();
    return task;
}

/* The local head is the only queued RT task that may advance immediately
 * on this source. Keeping its queue position avoids evicting it needlessly. */
static void ready_notify_rt_locked(struct kernel_cpu *source)
{
    if (!source->runqueue.rt_remote) return;
    struct kernel_task *head=source->runqueue.rt_first->owner;
    int head_can_run=ready_allowed_on(source,head) && !placement_preceded(head,source->current);
#if BOAROS_USER_SMP
    head_can_run &= source->logical_id || !scheduler.rt_services.rt_first;
#endif
    uint64_t first=head_can_run?head->rt_candidate.node.key+1U:0;
    for (struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next) {
        if (cpu==source || !kernel_cpu_online(cpu)) continue;
        struct kernel_task *task=ready_rt_on(cpu,source,0,first);
        if (task && placement_class(task,cpu,ready_load(cpu))<2)
            kernel_cpu_request_schedule(cpu);
    }
}

static struct kernel_task *ready_pull_locked(struct kernel_cpu *cpu,int busy,unsigned minimum)
{
    struct kernel_task *best=0;
    for (struct kernel_cpu *other=scheduler.cpus;other;other=other->scheduler_next) {
        if (other==cpu || !other->pullable_ready) continue;
        struct kernel_task *rt=ready_rt_on(cpu,other,minimum,0);
        if (rt) {
            best=rt;
            minimum=rt->scheduling.priority;
        } else if (!busy && !minimum && !best) {
            /* The index covers affinity. A real-time reservation can also
             * exclude a user task on this slow path. */
            for (struct kernel_sched_node *node=kernel_sched_fair_pick_cpu(&other->runqueue,cpu->logical_id);node;
                 node=kernel_sched_next(&other->runqueue,node)) {
                struct kernel_task *task=node->owner;
                if (task->wait.on_cpu || task->ready_cpu!=other) __builtin_trap();
                if (ready_allowed_on(cpu,task)) { best=task; break; }
            }
        }
    }
    return best;
}
#endif

static void note_cgroup_refill(struct kernel_sched_runqueue *queue,uint64_t until)
{
    if(until && (!queue->cgroup_refill || until<queue->cgroup_refill))queue->cgroup_refill=until;
}

static struct kernel_sched_node *cgroup_ready_pick(struct kernel_cpu *cpu,
    struct kernel_sched_runqueue *queue,struct kernel_sched_node *first,uint64_t now)
{
    queue->cgroup_refill=0;
    if(first && first->priority)return first;
    struct kernel_sched_node *best=NULL;
    for(struct kernel_avl_node *n=kernel_avl_first(queue->fair_root);n;
        n=kernel_avl_next(queue->fair_root,n)) {
        struct kernel_sched_node *fair=(struct kernel_sched_node *)n;
        const struct kernel_task *task=fair->owner;
        uint64_t until=kernel_cgroup_cpu_throttled(task,now);
        if(until){note_cgroup_refill(queue,until);continue;}
#if BOAROS_USER_SMP
        if(user_reserved_out_locked(cpu,fair->owner))continue;
#endif
        if(!best || kernel_cgroup_cpu_compare(task,best->owner,kernel_cgroup_cpu_number(cpu))<0)best=fair;
    }
    return best;
}

struct kernel_task *ready_best_locked(void)
{
    KERNEL_RUN_SET(runs);
    struct kernel_cpu *cpu=kernel_cpu_current();
    int eligible=rt_eligible(cpu);
    struct kernel_sched_runqueue *queue=cpu_queue(cpu);
    struct kernel_sched_node *node=kernel_sched_pick(queue,eligible);
    if(node && node->priority==KERNEL_SCHED_DL_READY)return node->owner;
    if(kernel_cgroup_cpu_active())node=cgroup_ready_pick(cpu,queue,node,kernel_time_raw_ns());
#if BOAROS_USER_SMP
    if (!cpu->logical_id) {
        struct kernel_sched_node *service=kernel_sched_pick(&scheduler.rt_services,eligible);
        if (service) return service->owner;
    }
#endif
#if BOAROS_USER_SMP
    if (node && user_reserved_out_locked(cpu,node->owner)) {
        struct kernel_sched_node *reservation=kernel_sched_pick(&cpu->user_reservations,eligible);
        struct kernel_task *owner=reservation->owner;
        node=owner->ready_node.queued && !owner->user_service &&
            owner->ready_cpu==cpu ? &owner->ready_node : 0;
    }
#endif
#if BOAROS_MAX_CPUS > 1
    struct kernel_task *current=cpu->current;
    int busy=current && !current->idle && (current->state==KERNEL_THREAD_STATE_RUNNING ||
        current->state==KERNEL_THREAD_STATE_READY);
    unsigned minimum=busy && ready_allowed_on(cpu,current)?(unsigned)current->scheduling.priority:0;
    if (node && node->priority>minimum) minimum=node->priority;
    /* Busy CPUs only pull strictly higher RT work. Equal-priority yield
     * and RR expiration still use the local FIFO. */
    struct kernel_task *pulled=ready_pull_locked(cpu,busy,minimum);
    if (pulled && (!node || pulled->scheduling.priority>(int)node->priority)) return pulled;
#endif
    return node ? node->owner : 0;
}
#if BOAROS_USER_SMP
static void ready_remove_owned(struct kernel_task *task)
#else
#define ready_remove_owned ready_remove_locked
void ready_remove_locked(struct kernel_task *task)
#endif
{
    if(task->sched_deadline) {
#if BOAROS_MAX_CPUS > 1
        struct kernel_cpu *owner=task->ready_cpu;
        task->ready_cpu=NULL;
#else
        struct kernel_cpu *owner=kernel_cpu_current();
#endif
        kernel_sched_dequeue(cpu_queue(owner),&task->ready_node);
        return;
    }
#if BOAROS_MAX_CPUS > 1
    if (!task->ready_cpu || !task->ready_node.queued) __builtin_trap();
    struct kernel_cpu *owner=task->ready_cpu;
    struct kernel_sched_runqueue *queue=ready_queue(task,owner);
    if (queue==&owner->runqueue) {
        if (task->ready_node.priority) ready_rt_index_locked(task,0);
        if ((task->cpu_mask ? task->cpu_mask : 1U)&~(1U<<owner->logical_id)) {
            if (!owner->pullable_ready) __builtin_trap();
#if BOAROS_USER_SMP
            if (!task->ready_node.priority && task->fair_candidate.next)
                fair_list_remove(&task->fair_candidate);
            __atomic_store_n(&owner->pullable_ready,owner->pullable_ready-1U,__ATOMIC_RELAXED);
#else
            owner->pullable_ready--;
#endif
        }
    }
    if (!task->ready_node.priority) ready_wait_remove(queue,task);
    else task->rt_candidate=(struct kernel_sched_rt_candidate){0};
    dequeue_task(queue,&task->ready_node);
    task->ready_cpu=0;
#else
    ready_wait_remove(&scheduler.runqueue,task);
    dequeue_task(&scheduler.runqueue,&task->ready_node);
    task->wait.ready_flags &= ~(SCHED_READY_HANDOFF | SCHED_READY_READ);
#endif
}
#if BOAROS_USER_SMP
void ready_remove_locked(struct kernel_task *task)
{ KERNEL_RUN_SET(runs); ready_remove_owned(task); }
#endif

static void ready_trace_wakeup(struct kernel_task *task,int flags,struct kernel_cpu *target)
{
    if(!(flags&SCHED_READY_TRACE_WAKEUP))return;
    task->wait.ready_flags &= ~SCHED_READY_TRACE_WAKEUP;
    if(kernel_bpf_event_active(KERNEL_TRACE_SCHED_WAKEUP))
#if BOAROS_MAX_CPUS > 1
        kernel_bpf_sched_wakeup(task,target->logical_id);
#else
        kernel_bpf_sched_wakeup(task,0);
    (void)target;
#endif
}
static __attribute__((noinline)) void ready_request_timer_slow(struct kernel_cpu *target,
    struct kernel_task *task, struct kernel_sched_runqueue *queue)
{
    /* A first waiter can bring an unarmed or later timer forward. When wall
     * time still bounds the running task below its minimum interval, advance
     * only the timer deadline instead of triggering a full reschedule. */
    if (target != kernel_cpu_current()) {
#if BOAROS_USER_SMP
        /* A nonpreempting first peer only needs a deadline. While this
         * queue is locked, a running CPU can advance its timer but cannot
         * disarm it to go idle. An interrupt consuming the observed event
         * will recheck this queue before returning. */
        uint64_t armed = __atomic_load_n(&target->timer_deadline, __ATOMIC_ACQUIRE);
        if (armed && queue->count == 1) {
            uint64_t event = kernel_time_ticks_to_ns(armed);
            uint64_t last = target->rt_bandwidth.last_account_ns;
            const struct kernel_sched_policy *running = &target->current->scheduling;
            uint32_t slice = kernel_sched_fair_slice(running);
            uint32_t used = running->fair_slice_used;
            if (event > task->ready_wait_deadline - READY_WAIT_NS &&
                event <= task->ready_wait_deadline && event >= last &&
                used < slice && event - last <= slice - used)
                return;
        }
#endif
        kernel_cpu_request_schedule(target);
        return;
    }
    uint64_t now = task->ready_wait_deadline - READY_WAIT_NS;
    uint64_t last = target->rt_bandwidth.last_account_ns;
    uint64_t elapsed = now > last ? now - last : 0;
    uint32_t minimum = fair_run_minimum(&target->current->scheduling);
    int slice_expired = 0;
#if BOAROS_USER_SMP
    slice_expired = target->current->user_slice_expired != 0;
#endif
    if (queue->count != 1 || target->rotate_other || slice_expired ||
        elapsed + target->current->scheduling.fair_slice_used >= minimum) {
        kernel_cpu_request_schedule(target);
        return;
    }
    uint64_t delay = ready_wait_delay(target, task);
    uint32_t slice = kernel_sched_fair_slice(&target->current->scheduling);
    uint32_t used = target->current->scheduling.fair_slice_used;
    uint64_t fair = used >= slice ? 1 : slice - used;
    if (fair < delay) delay = fair;
    uint64_t target_ns = UINT64_MAX - last < delay ? UINT64_MAX : last + delay;
    uint64_t armed = target->timer_deadline;
    if (armed && armed == target->timer_deadline_cached &&
        target->timer_deadline_cached_ns <= target_ns)
        return;
    if (!target->timer_rearm_ns || target_ns < target->timer_rearm_ns)
        target->timer_rearm_ns = target_ns;
    kernel_cpu_request_timer(target);
}

static void ready_enqueue_at_locked(struct kernel_task *task, int flags
#if BOAROS_MAX_CPUS > 1
    ,struct kernel_cpu *target
#endif
    )
{
    if (task->wait.on_cpu) __builtin_trap();
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_ready(&task->cost);
#endif
    if (!task->accounted) scheduler_task_publish_locked(task);
    task->next=0;
    if(task->sched_deadline) {
#if BOAROS_MAX_CPUS > 1
        target=task->sched_deadline->home;
#if BOAROS_USER_SMP
        if(task->user_service)target=arch_smp_cpu(0);
#endif
        task->ready_cpu=target;
#else
        struct kernel_cpu *target=kernel_cpu_current();
#endif
        dl_enqueue(cpu_queue(target),task,kernel_time_raw_ns());
        ready_trace_wakeup(task,flags,target);
        /* Also publishes a newly earlier replenishment timer. */
        kernel_cpu_request_schedule(target);
        return;
    }
#if BOAROS_MAX_CPUS > 1
    if (task->ready_cpu) __builtin_trap();
    if (!target) target=ready_place_locked(task,flags);
    task->ready_cpu=target;
    fair_place(task,target);
    struct kernel_sched_runqueue *queue=ready_queue(task,target);
    enqueue_task(queue,&task->ready_node,task,flags&SCHED_READY_HEAD);
    if (queue==&target->runqueue && task->ready_node.priority) {
        rt_index_order(queue,&task->rt_candidate,task->ready_node.priority,flags&SCHED_READY_HEAD);
        ready_rt_eligibility_locked(task);
    }
    /* Requested masks change only after dequeue. Unlike effective affinity,
     * these do not change when an outstanding RT reservation is released. */
    if (queue==&target->runqueue &&
        ((task->cpu_mask ? task->cpu_mask : 1U)&~(1U<<target->logical_id))) {
        if (target->pullable_ready==UINT32_MAX) __builtin_trap();
#if BOAROS_USER_SMP
        if (!task->ready_node.priority && !task->user_service)
            fair_list_append(&target->fair_candidates,&task->fair_candidate);
        __atomic_store_n(&target->pullable_ready,target->pullable_ready+1U,__ATOMIC_RELAXED);
#else
        target->pullable_ready++;
#endif
    }
#else
    struct kernel_cpu *target=task->cpu?task->cpu:kernel_cpu_current();
    fair_place(task,target);
    struct kernel_sched_runqueue *queue=&scheduler.runqueue;
    enqueue_task(queue,&task->ready_node,task,flags&SCHED_READY_HEAD);
#endif
    ready_wait_append(queue,task);
    ready_trace_wakeup(task,flags,target);
    int preempt=!target->current || target->current->idle ||
        task->scheduling.priority>target->current->scheduling.priority ||
        fair_preempts(task,target->current,queue);
#if BOAROS_USER_SMP
    preempt |= is_rt_service(task) && !is_rt_service(target->current);
#endif
    if (preempt) {
        kernel_cpu_request_schedule(target);
    } else if (!task->ready_node.priority && task->ready_wait_next==task &&
               ready_wait_short_queue(queue) && ready_wait_fair(target->current) &&
               task->scheduling.nice==target->current->scheduling.nice) {
        ready_request_timer_slow(target, task, queue);
    }
#if BOAROS_MAX_CPUS > 1
    if (is_rt(task)) ready_notify_rt_locked(target);
#endif
}
void ready_enqueue_locked(struct kernel_task *task,int flags)
{
#if BOAROS_USER_SMP
    /* A new fair task has no source queue. A sole destination, or an
     * eligible idle CPU with an empty queue, needs no global load scan.
     * Unlocked current slots are hints only. Recheck under the target lock. */
    if (!flags && !task->fair_queue && task->arch.user_mode && !task->user_service &&
        !task->reservation_cpu && !task->sched_deadline && !task->scheduling.priority) {
        unsigned mask=effective_cpu_mask(task);
        int pinned=!(mask & (mask-1U));
        struct kernel_cpu *target=NULL;
        for (struct kernel_cpu *c=scheduler.cpus;c;c=c->scheduler_next) {
            if (!(mask & (1U<<c->logical_id))) continue;
            if (pinned) { target=c;break; }
            if (__atomic_load_n(&c->current,__ATOMIC_ACQUIRE)==c->idle &&
                (!target || placement_tie(task,c,target))) target=c;
        }
        if (target && !kernel_raw_lock_owned(kernel_run_lock(target))) {
            KERNEL_RAW_SCOPE(run,kernel_run_lock(target));
            if (pinned || (!ready_load(target) && !user_reserved_out_locked(target,task))) {
                ready_enqueue_at_locked(task,flags,target);
                return;
            }
        }
    }
#endif
    KERNEL_RUN_SET(runs);
    ready_enqueue_at_locked(task,flags
#if BOAROS_MAX_CPUS > 1
        ,0
#endif
        );
}
void ready_remove(struct kernel_task *task)
{ KERNEL_RAW_SCOPE(guard, &kernel_wait_domain); ready_remove_locked(task); }
void ready_enqueue(struct kernel_task *task, int head)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    KERNEL_RUN_SET(runs);
    if (task->wait.on_cpu) {
        if (task->wait.ready_pending) __builtin_trap();
        task->wait.ready_pending = 1;
        task->wait.ready_flags = head;
    } else ready_enqueue_locked(task, head);
}
void ready_append(struct kernel_task *task) { ready_enqueue(task, 0); }
static struct kernel_task *claim_next_locked(struct kernel_cpu *cpu,
    struct kernel_task *previous, struct kernel_task *next)
{
    if (!cpu || cpu != kernel_cpu_current() || !previous || cpu->current != previous ||
        cpu->switch_previous || !previous->wait.on_cpu
#if BOAROS_USER_SMP
        || (BOAROS_LOCK_DEBUG && !kernel_raw_lock_owned(kernel_run_lock(cpu)))
#else
        || !cpu->raw_locks || cpu->raw_locks->lock != &kernel_wait_domain
#endif
        ) __builtin_trap();
    if (!next) next = cpu->idle;
    if (next == previous) return 0;
    if(previous->sched_deadline && (previous->state==KERNEL_THREAD_STATE_BLOCKED ||
       previous->state==KERNEL_THREAD_STATE_STOPPED))previous->sched_deadline->dormant=1;
    /* 等待通知或 SIGCONT 可在切离前把状态改回 READY。只有确实
     * 带着睡眠/停止状态离开 CPU 才结束连续 RT；迁移和节流仍是 READY。
     * DUE 只在计数非零后发布；按历史计数判断，退出 RT 或取消限额后也要清理。 */
    if ((previous->state == KERNEL_THREAD_STATE_BLOCKED ||
         previous->state == KERNEL_THREAD_STATE_STOPPED) && previous->rttime_ticks) {
        previous->rttime_ticks = 0;
        if (__atomic_fetch_and(&previous->resource_flags,
                ~KERNEL_RESOURCE_RTTIME_DUE,__ATOMIC_RELAXED) & KERNEL_RESOURCE_RTTIME_DUE)
            scheduler_cpu_timer_update_locked(previous,1);
    }
#if BOAROS_USER_SMP
    if (previous->state==KERNEL_THREAD_STATE_EXITED) {
        scheduler_user_reservation_release_locked(previous);
#if BOAROS_COST_DIAGNOSTICS
        finish_service_sample_locked(previous);
#endif
    }
#endif
    if (!next || next->wait.on_cpu || (next->idle && next->cpu != cpu)) __builtin_trap();
#if BOAROS_MAX_CPUS == 1
    scheduler.runqueue.serving_read = read_completion(next) && ready_wait_fair(next);
#endif
    if (!next->idle) {
        ready_remove_owned(next);
#if BOAROS_USER_SMP
        if (cpu->logical_id) next->service_origin=0;
#endif
        fair_place(next,cpu);
        if(kernel_cgroup_cpu_active())kernel_cgroup_cpu_pick(next,kernel_cgroup_cpu_number(cpu));
        next->scheduling.fair_slice_used=0;
#if BOAROS_USER_SMP
        if (!next->user_service && next->reservation_cpu==cpu)
            scheduler_user_reservation_release_locked(next);
#endif
#if BOAROS_USER_SMP
        __atomic_store_n(&next->state,KERNEL_THREAD_STATE_RUNNING,__ATOMIC_RELAXED);
#else
        next->state = KERNEL_THREAD_STATE_RUNNING;
#endif
    }
    kernel_rseq_mark(&next->rseq);
    /* 摘队列与取得执行owner是同一发布点，旧owner由新栈交接释放。 */
#if BOAROS_USER_SMP
    __atomic_store_n(&next->wait.on_cpu,1,__ATOMIC_RELAXED);
    __atomic_store_n(&next->cpu,cpu,__ATOMIC_RELEASE);
    __atomic_store_n(&cpu->current,next,__ATOMIC_RELEASE);
#else
    next->wait.on_cpu = 1;
    next->cpu = cpu;
    cpu->current = next;
#endif
    cpu->switch_previous = previous;
    cpu->rotate_other = 0;
    cpu->timer_rearm_ns = 0;
    if (__atomic_load_n(&cpu->need_resched, __ATOMIC_RELAXED) & KERNEL_CPU_RESCHED_TIMER)
        (void)kernel_cpu_consume_timer(cpu);
#if BOAROS_MAX_CPUS > 1
    if (is_rt(next)) ready_notify_rt_locked(cpu);
#endif
    return next;
}

struct kernel_task *scheduler_select_next_locked(struct kernel_cpu *cpu,
    struct kernel_task *previous, int ready_allowed)
{
    KERNEL_RUN_SET(runs);
#if BOAROS_MAX_CPUS == 1
    /* The peer blocked before reaching user return. Do not strand its
     * cleanup work, even when the only other task is the idle task. */
    if (kernel_cpu_schedule_requested(cpu) & SCHED_REAP_ON_RETURN) {
        __atomic_fetch_and(&cpu->need_resched, ~SCHED_REAP_ON_RETURN, __ATOMIC_RELAXED);
        scheduler_wake_local_cleanup_locked();
    }
#endif
#if BOAROS_USER_SMP
    if (previous->state!=KERNEL_THREAD_STATE_RUNNING && previous->state!=KERNEL_THREAD_STATE_READY)
        scheduler_user_reservation_release_locked(previous);
#endif
    struct kernel_task *next=ready_allowed?ready_best_locked():0;
    int parked=previous->state==KERNEL_THREAD_STATE_BLOCKED;
    return claim_next_locked(cpu,previous,ready_wait_pick(cpu,next,ready_wait_head(cpu,next,parked,0),parked));
}

/* Every CPU folds its local waits into the scheduling deadline. CPU0
 * additionally owns the wall timers and the shared timeout queue. */
static uint64_t event_deadline_locked(struct kernel_cpu *cpu,uint64_t deadline)
{
#if BOAROS_USER_SMP
    uint64_t first = __atomic_load_n(&scheduler.deadlines[cpu->logical_id].first,__ATOMIC_ACQUIRE);
    if (first && (!deadline || first < deadline)) deadline = first;
    uint64_t io = scheduler.deadlines[io_deadline_index(cpu->logical_id)].first;
    if (io && (!deadline || io < deadline)) deadline = io;
    if (cpu->logical_id) return deadline;
#else
#if BOAROS_MAX_CPUS > 1
    if (cpu->logical_id) return deadline;
#else
    (void)cpu;
#endif
    struct kernel_task *blocked = deadline_index_first();
    if (blocked != 0 && (!deadline || blocked->wait.deadline < deadline))
        deadline = blocked->wait.deadline;
#endif
    uint64_t event=signal_real_timer_deadline();
    if (event && (!deadline || event<deadline)) deadline=event;
    event=kernel_timer_fd_deadline();
    if (event && (!deadline || event<deadline)) deadline=event;
    event=kernel_posix_timer_deadline();
    if (event && (!deadline || event<deadline)) deadline=event;
    return deadline;
}

#define READY_WAIT_DELAY_UNKNOWN UINT64_MAX
static uint64_t scheduler_deadline_with_wait_locked(struct kernel_cpu *cpu,uint64_t waiting)
{
    uint64_t delay = kernel_rt_bandwidth_delay(&cpu->rt_bandwidth,
        is_rt(cpu->current),
#if BOAROS_MAX_CPUS > 1
        (cpu->runqueue.rt_first!=0)
#if BOAROS_USER_SMP
        || (!cpu->logical_id && scheduler.rt_services.rt_first)
#endif
        );
#else
        scheduler.runqueue.rt_first!=0);
#endif
    if (cpu->current && cpu->current != cpu->idle &&
        cpu->current->scheduling.policy == KERNEL_SCHED_RR) {
        uint64_t slice = cpu->current->scheduling.rr_remaining_ns;
        if (!slice) slice = 1;
        if (!delay || slice < delay) delay = slice;
    }
    if(cpu->current && !cpu->current->idle && !cpu->current->scheduling.priority && cpu_queue(cpu)->fair_root) {
        uint32_t slice=kernel_sched_fair_slice(&cpu->current->scheduling);
        uint32_t used=cpu->current->scheduling.fair_slice_used;
        uint64_t fair=used>=slice?1:slice-used;
        if (waiting==READY_WAIT_DELAY_UNKNOWN) {
            waiting=0;
            if (ready_wait_short_queue(cpu_queue(cpu)) && ready_wait_fair(cpu->current) &&
                ready_wait_pending(cpu_queue(cpu),cpu->current->scheduling.nice)) {
                struct kernel_sched_node *first=kernel_sched_pick(cpu_queue(cpu),0);
                struct kernel_task *oldest=ready_wait_head(cpu,first?first->owner:0,0,0);
                if (oldest && oldest->scheduling.nice==cpu->current->scheduling.nice) {
                    waiting=ready_wait_delay(cpu,oldest);
                    if (!waiting) waiting=1;
                }
            }
        }
        if (waiting && waiting<fair) fair=waiting;
        if(!delay||fair<delay)delay=fair;
    }
#if BOAROS_USER_SMP
    if (cpu->current && !cpu->current->idle && !cpu->current->scheduling.priority &&
        cpu->fair_candidates.next!=&cpu->fair_candidates) {
        uint64_t now=cpu->rt_bandwidth.last_account_ns;
        uint64_t balance=cpu->fair_balance_next_ns>now?cpu->fair_balance_next_ns-now:FAIR_BALANCE_NS;
        if (!delay || balance<delay) delay=balance;
    }
#endif
    struct kernel_sched_runqueue *queue=cpu_queue(cpu);
    if(kernel_cgroup_cpu_active()) {
        uint64_t now=cpu->rt_bandwidth.last_account_ns;
        uint64_t quota=kernel_cgroup_cpu_delay(cpu->current,now);
        if(quota && (!delay || quota<delay))delay=quota;
        if(queue->cgroup_refill>now && (!delay || queue->cgroup_refill-now<delay))
            delay=queue->cgroup_refill-now;
    }
    if(cpu->current && cpu->current->sched_deadline) {
        uint64_t remaining=cpu->current->sched_deadline->remaining;
        if(remaining && (!delay || remaining<delay))delay=remaining;
    }
    if(queue->dl_throttled) {
        uint64_t next=kernel_avl_first(queue->dl_throttled)->key;
        uint64_t now=cpu->rt_bandwidth.last_account_ns;
        uint64_t replenish=next>now?next-now:1;
        if(!delay || replenish<delay)delay=replenish;
    }
    uint64_t deadline = 0;
    if (delay && kernel_time_is_initialized()) {
        uint64_t now = cpu->rt_bandwidth.last_account_ns;
        uint64_t target = UINT64_MAX - now < delay ? UINT64_MAX : now + delay;
        enum kernel_time_status status = kernel_time_deadline_from_raw(target, &deadline);
        if (status == KERNEL_TIME_STATUS_DEADLINE_PASSED) deadline = arch_time_read() + 1U;
        else if (status != KERNEL_TIME_STATUS_OK) __builtin_trap();
    }
    return event_deadline_locked(cpu,deadline);
}

uint64_t scheduler_deadline_locked(struct kernel_cpu *cpu)
{ return scheduler_deadline_with_wait_locked(cpu,READY_WAIT_DELAY_UNKNOWN); }

void scheduler_arm_timer(uint64_t deadline)
{
    if(__builtin_expect(kernel_bpf_events_active(KERNEL_BPF_PERF_SAMPLE),0)){
        uint64_t sample=kernel_bpf_perf_next_event();
        if(sample && (!deadline || (int64_t)(sample-deadline)<0))deadline=sample;
    }
    struct kernel_cpu *cpu = kernel_cpu_current();
    uint64_t armed = cpu->timer_deadline;
    /* Keep an already-armed earlier hardware event while a task is running
     * instead of disarming and rearming the comparator across short waits.
     * Idle CPUs still disarm so they do not wake early. */
    if (armed==deadline) return;
    if (armed && cpu->current != cpu->idle &&
        (!deadline || (int64_t)(deadline - armed) >= 0))
        return;
    enum arch_timer_status status = arch_timer_set_scheduler_deadline(deadline);
    if (status != ARCH_TIMER_STATUS_OK && status != ARCH_TIMER_STATUS_NOT_STARTED) __builtin_trap();
}

void scheduler_rearm_timer_return(void)
{
    struct kernel_cpu *cpu = kernel_cpu_current();
    uint64_t target_ns = cpu->timer_rearm_ns;
    cpu->timer_rearm_ns = 0;
    if (target_ns && kernel_time_is_initialized()) {
        uint64_t deadline = 0;
        enum kernel_time_status status = kernel_time_deadline_from_raw(target_ns, &deadline);
        if (status == KERNEL_TIME_STATUS_DEADLINE_PASSED) deadline = arch_time_read() + 1U;
        else if (status != KERNEL_TIME_STATUS_OK) __builtin_trap();
        scheduler_arm_timer(deadline);
        uint64_t armed = cpu->timer_deadline;
        if (armed && (int64_t)(armed - deadline) <= 0 &&
            (cpu->timer_deadline_cached != armed || target_ns < cpu->timer_deadline_cached_ns)) {
            cpu->timer_deadline_cached = armed;
            cpu->timer_deadline_cached_ns = target_ns;
        }
    } else {
        scheduler_rearm_timer();
    }
}

void scheduler_rearm_timer(void)
{
    uintptr_t irq = arch_interrupt_save();
    uint64_t deadline;
    {
#if BOAROS_USER_SMP
        KERNEL_RAW_SCOPE(guard,kernel_run_lock(kernel_cpu_current()));
#else
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
#endif
        deadline = scheduler_deadline_locked(kernel_cpu_current());
    }
    scheduler_arm_timer(deadline);
    arch_interrupt_restore(irq);
}

void kernel_scheduler_deadline_changed(void) { scheduler_rearm_timer(); }

#if BOAROS_USER_SMP
int scheduler_local_task(const struct kernel_task *task,const struct kernel_cpu *cpu)
{
    return task->accounted && !task->scheduling.priority && !task->user_service &&
        !task->reservation_cpu && !task->rttime_ticks &&
        (effective_cpu_mask(task)&(1U<<cpu->logical_id));
}

void scheduler_ready_local_locked(struct kernel_task *task,struct kernel_cpu *cpu)
{
    unsigned mask=effective_cpu_mask(task);
    /* Consume an I/O completion on the interrupt CPU if it was idle
     * and both queues are already protected. Keep service CPU0 free. */
    if (task->wait.interruptible==KERNEL_WAIT_BLOCK_IO && task->arch.user_mode &&
        !task->sched_deadline && !kernel_cgroup_cpu_active()) {
        struct kernel_cpu *here=kernel_cpu_current();
        if (here->logical_id && here->logical_id<cpu->logical_id &&
            (mask&(1U<<here->logical_id)) && kernel_raw_lock_owned(kernel_run_lock(here)) &&
            here->current==here->idle && !here->runqueue.count &&
            !here->user_reservations.rt_first && !here->remote_rt_ready &&
            !here->runqueue.dl_throttled && kernel_cpu_online(here)) {
            ready_enqueue_at_locked(task,task->wait.ready_flags,here);
            return;
        }
    }
    /* A service transition can leave a formerly remote task on CPU0.
     * Reuse its next real wake instead of forcing a switch at return. */
    unsigned home = !cpu->logical_id ? task->service_origin : 0;
    if (home && !(mask & (1U << home))) home=0;
    /* If this is the only ready task on a busy CPU, an idle peer would
     * otherwise have to take both queue locks to pull it back out. Acquire
     * a second lock only in ascending order, then recheck the destination. */
    if ((cpu->current!=cpu->idle || home) && !cpu->runqueue.count && task->arch.user_mode &&
        !(task->wait.ready_flags & SCHED_READY_LOCAL) && !task->sched_deadline &&
        (mask & (mask-1U)) && !kernel_cgroup_cpu_active() &&
        kernel_cpu_current()->raw_locks->lock == kernel_run_lock(cpu)) {
        for (struct kernel_cpu *other=__atomic_load_n(&scheduler.cpus,__ATOMIC_ACQUIRE);other;
             other=other->scheduler_next) {
            if ((home && cpu->current==cpu->idle && other->logical_id!=home) ||
                other->logical_id <= cpu->logical_id || !(mask & (1U << other->logical_id)) ||
                !kernel_cpu_online(other) || __atomic_load_n(&other->current,__ATOMIC_ACQUIRE)!=other->idle ||
                kernel_cpu_schedule_requested(other)) continue;
            KERNEL_RAW_SCOPE(dest,kernel_run_lock(other));
            if (other->current==other->idle && !other->runqueue.count &&
                !other->user_reservations.rt_first && !other->remote_rt_ready &&
                !other->runqueue.dl_throttled && kernel_cpu_online(other)) {
                ready_enqueue_at_locked(task,task->wait.ready_flags,other);
                return;
            }
            break;
        }
    }
    ready_enqueue_at_locked(task,task->wait.ready_flags,cpu);
    /* Unordered pairs and a lost race use the ordinary idle-pull path. */
    if ((cpu->current!=cpu->idle || cpu->runqueue.count>1) && (mask&(mask-1U))) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        for (struct kernel_cpu *other=__atomic_load_n(&scheduler.cpus,__ATOMIC_ACQUIRE);other;
             other=other->scheduler_next) {
            if (other!=cpu && (mask&(1U<<other->logical_id)) && kernel_cpu_online(other) &&
                __atomic_load_n(&other->current,__ATOMIC_ACQUIRE)==other->idle &&
                !kernel_cpu_schedule_requested(other)) {
                kernel_cpu_request_schedule(other);
                break;
            }
        }
    }
}

static int local_queue_eligible(struct kernel_cpu *cpu,struct kernel_task *current,int blocked)
{
    return (current->idle || (scheduler_local_task(current,cpu) && !current->user_slice_expired &&
        (blocked || current->state==KERNEL_THREAD_STATE_RUNNING))) && !cpu->user_reservations.rt_first &&
        (cpu->logical_id || !scheduler.rt_services.rt_first) &&
        !cpu->runqueue.rt_first && !cpu->runqueue.dl_ready && !cpu->runqueue.dl_throttled;
}

static int remote_rt_ready(const struct kernel_cpu *cpu)
{
    /* 调用者持目标核锁。RT入队和资格更新持共同控制及所有队列锁，
     * 因此在本次领取前不会悄悄出现可迁移的更高优先级任务。 */
    return cpu->remote_rt_ready!=0;
}

static int pull_destination_state(struct kernel_cpu *cpu, struct kernel_task *current, int blocked)
{
    if (!local_queue_eligible(cpu,current,blocked) || remote_rt_ready(cpu)) return -1;
    return !cpu->runqueue.count && !(blocked && current->wait.ready_pending);
}

/* 空闲核只借实际来源和目标两把队列锁。来源选中前旧栈必已归还；
 * 领取时一次完成摘除、CPU归属发布和执行权转交。RT由共同策略仲裁。 */
static __attribute__((noinline)) int try_pull_ordinary(struct kernel_cpu *cpu,
    struct kernel_task *current,int blocked,struct kernel_task **selected,uint64_t *deadline)
{
    for (struct kernel_cpu *source=__atomic_load_n(&scheduler.cpus,__ATOMIC_ACQUIRE);source;
         source=source->scheduler_next) {
        if (source==cpu || !__atomic_load_n(&source->pullable_ready,__ATOMIC_RELAXED)) continue;
        struct kernel_task *next=0;
        {
            struct kernel_raw_lock *one=kernel_run_lock(cpu),*two=kernel_run_lock(source);
            bool source_first=cpu->logical_id>source->logical_id;
            if (source_first) { one=two; two=kernel_run_lock(cpu); }
            KERNEL_RAW_SCOPE(first,one);
            /* The first lock can already rule out this transfer. Keep an
             * eligible source node stable while acquiring the destination. */
            struct kernel_sched_node *node=NULL;
            if (source_first) {
                node=kernel_sched_fair_pick_cpu(&source->runqueue,cpu->logical_id);
                if (!node) continue;
            } else {
                int state=pull_destination_state(cpu,current,blocked);
                if (state<=0) return state;
            }
            KERNEL_RAW_SCOPE(second,two);
            if (source_first) {
                int state=pull_destination_state(cpu,current,blocked);
                if (state<=0) return state;
            } else node=kernel_sched_fair_pick_cpu(&source->runqueue,cpu->logical_id);
            if (node) {
                next=node->owner;
                /* A blocking thread can hand off directly to an untimed
                 * peer in the same address space. Otherwise leave a sole
                 * wakeup with its idle owner, already entering the scheduler.
                 * New tasks and surplus work can still be pulled. */
                bool handoff=blocked && !current->wait.deadline && !next->wait.deadline &&
                    current->mm.record && current->mm.record==next->mm.record;
                if (!handoff && source->current==source->idle && source->runqueue.count==1 &&
                    kernel_wait_record_phase(&next->wait)==KERNEL_WAIT_NOTIFIED &&
                    kernel_cpu_online(source) && !remote_rt_ready(source) &&
                    local_queue_eligible(source,source->idle,0) &&
                    scheduler_local_task(next,source) && !kernel_cgroup_cpu_active()) continue;
                if (!scheduler_local_task(next,cpu) ||
                    (kernel_cgroup_cpu_active() && kernel_cgroup_cpu_throttled(next,kernel_time_raw_ns())))return -1;
            }
            if (next) {
                account_cpu(cpu,kernel_time_raw_ns());
                if (current->idle) cpu->idle_context_saved=1;
                if (!blocked) (void)kernel_cpu_consume_schedule(cpu);
                next=claim_next_locked(cpu,current,next);
                if (!next) __builtin_trap();
                *deadline=scheduler_deadline_locked(cpu);
            }
        }
        if (next) {
            *selected=next;
            return 1;
        }
    }
    return 0;
}

/* Correct persistent skew without turning every local slice into global
 * arbitration. A source offers at most one off-CPU task per 20 ms. Pairwise
 * moves must reduce the weighted load gap by at least one quarter; an equal
 * 2:1 split is already indivisible and must not bounce a task between CPUs. */
static uint64_t fair_load(const struct kernel_cpu *cpu)
{
    const struct kernel_task *current=cpu->current;
    return cpu->runqueue.fair_weight+(current && !current->idle &&
        !current->scheduling.priority &&
        (current->state==KERNEL_THREAD_STATE_RUNNING || current->state==KERNEL_THREAD_STATE_READY)
        ? kernel_sched_weight(&current->scheduling):0);
}

/* Stage a bounded FIFO prefix once. All target pairs see the same batch,
 * minus tasks that leave the source queue. New arrivals go on the source
 * FIFO, and skipped candidates go behind the waiting tasks at batch end. */
static uint32_t fair_balance_stage(struct kernel_cpu *cpu,struct kernel_fair_link *batch)
{
    struct kernel_fair_link *head=&cpu->fair_candidates,*last=head;
    uint32_t mask=0;
    for (unsigned n=0;n<FAIR_BALANCE_BATCH && last->next!=head;n++) {
        last=last->next;
        mask |= effective_cpu_mask(fair_candidate_task(last));
    }
    if (last!=head) fair_list_move(head,last,batch);
    return mask & ~(1U<<cpu->logical_id);
}

static __attribute__((noinline)) void balance_ordinary(struct kernel_cpu *cpu)
{
    if (!__atomic_load_n(&cpu->pullable_ready,__ATOMIC_RELAXED)) return;
    uint64_t now=kernel_time_raw_ns();
    struct kernel_fair_link batch={&batch,&batch};
    uint32_t targets;
    unsigned start;
    {
        KERNEL_RAW_SCOPE(guard,kernel_run_lock(cpu));
        if (cpu->fair_candidates.next==&cpu->fair_candidates ||
            !local_queue_eligible(cpu,cpu->current,0) || remote_rt_ready(cpu) ||
            now<cpu->fair_balance_next_ns) return;
        cpu->fair_balance_next_ns=now+FAIR_BALANCE_NS;
        targets=fair_balance_stage(cpu,&batch);
        /* Rotate among legal destinations when more than one can take work. */
        start=cpu->fair_balance_cursor++%BOAROS_MAX_CPUS;
    }
    for (unsigned n=0;n<BOAROS_MAX_CPUS;n++) {
        unsigned id=(start+n)%BOAROS_MAX_CPUS;
        if (!(targets&(1U<<id))) continue;
        struct kernel_cpu *target=__atomic_load_n(&scheduler.cpus,__ATOMIC_ACQUIRE);
        while (target && target->logical_id!=id) target=target->scheduler_next;
        if (!target || !kernel_cpu_online(target)) continue;
        struct kernel_raw_lock *one=kernel_run_lock(cpu),*two=kernel_run_lock(target);
        if (cpu->logical_id>target->logical_id) {one=two;two=kernel_run_lock(cpu);}
        KERNEL_RAW_SCOPE(first,one);
        KERNEL_RAW_SCOPE(second,two);
        if (batch.next==&batch || !local_queue_eligible(cpu,cpu->current,0) ||
            remote_rt_ready(cpu)) break;
        if (!local_queue_eligible(target,target->current,0) || remote_rt_ready(target)) continue;
        uint64_t source_load=fair_load(cpu),target_load=fair_load(target);
        if (source_load<=target_load) continue;
        uint64_t gap=source_load-target_load,best_gap=gap;
        struct kernel_task *best=0;
        for (struct kernel_fair_link *link=batch.next;link!=&batch;link=link->next) {
            struct kernel_task *task=fair_candidate_task(link);
            if (task->wait.on_cpu || task->ready_cpu!=cpu) __builtin_trap();
            if (!scheduler_local_task(task,target)) continue;
            uint64_t twice=2U*(uint64_t)task->ready_node.fair_weight;
            uint64_t after=gap>twice?gap-twice:twice-gap;
            if (after<best_gap && gap-after>=(gap+3U)/4U) {best=task;best_gap=after;}
        }
        if (!best) continue;
        /* Both clocks and owners are locked. Preserve virtual-runtime lag
         * and the partial slice. Execution stays with the destination picker. */
        ready_remove_owned(best);
        ready_enqueue_at_locked(best,SCHED_READY_LOCAL,target);
        kernel_cpu_request_schedule(target); /* Also arm its first fair slice. */
        break;
    }
    /* No link to the temporary sentinel may outlive the balance attempt. */
    KERNEL_RAW_SCOPE(guard,kernel_run_lock(cpu));
    if (batch.next!=&batch) fair_list_move(&batch,batch.previous,&cpu->fair_candidates);
}

static int select_local_locked(struct kernel_cpu *cpu,struct kernel_task *current,
    int blocked,int rotate,int voluntary,int consumed,struct kernel_task **selected,uint64_t *deadline)
{
    if (!local_queue_eligible(cpu,current,blocked)) return 0;
    if (remote_rt_ready(cpu)) return 0;
    struct kernel_sched_node *head=kernel_sched_pick(&cpu->runqueue,1);
    uint64_t now=kernel_time_raw_ns(),refill=0;
    bool grouped=kernel_cgroup_cpu_active();
    int parked=blocked && current->state==KERNEL_THREAD_STATE_BLOCKED;
    bool handing_off=parked && !grouped;
    struct kernel_task *normal=head?head->owner:0;
    if (!blocked && !rotate && !voluntary && !cpu->rotate_other && !grouped &&
        cpu->runqueue.count==1 && ready_wait_fair(normal) && ready_wait_fair(current) &&
        normal->scheduling.nice==current->scheduling.nice) {
        uint64_t elapsed=now-cpu->rt_bandwidth.last_account_ns;
        uint64_t minimum=fair_run_minimum(&current->scheduling);
        /* Wall time bounds the uncharged execution time. While even that
         * bound leaves the running task below its minimum, this peer only
         * needs a deadline. Account actual execution at the next decision. */
        if (elapsed+current->scheduling.fair_slice_used<minimum) {
            if (!consumed) (void)kernel_cpu_consume_schedule(cpu);
            cpu->timer_rearm_ns = 0;
            *deadline=scheduler_deadline_with_wait_locked(cpu,ready_wait_delay(cpu,normal));
            return 1;
        }
    }
    /* A committed ordinary waiter is leaving this CPU. It is already out
     * of selection, so charge its fair runtime once at old-stack handoff. */
    account_cpu_interval(cpu,now,handing_off);
    if(grouped) {
        head=cgroup_ready_pick(cpu,&cpu->runqueue,head,now);
        refill=kernel_cgroup_cpu_throttled(current,now);
        note_cgroup_refill(&cpu->runqueue,refill);
    }
    normal=head?head->owner:0;
    struct kernel_task *oldest=handing_off && cpu->runqueue.count==1 ? NULL :
        ready_wait_head(cpu,normal,parked,0);
    struct kernel_task *next=ready_wait_pick(cpu,normal,oldest,parked);
    if (blocked) {
        /* 唤醒在选择后继前到达时，当前栈仍归自己，无需切走再取回。 */
        if (!refill && current->wait.ready_pending && current->state==KERNEL_THREAD_STATE_READY) {
            current->wait.ready_pending=0;
            current->fair_sleep_floor=0;
            __atomic_store_n(&current->state,KERNEL_THREAD_STATE_RUNNING,__ATOMIC_RELAXED);
        } else *selected=claim_next_locked(cpu,current,next);
    } else {
        if (!consumed) (void)kernel_cpu_consume_schedule(cpu);
        cpu->timer_rearm_ns = 0;
        rotate |= cpu->rotate_other;
        cpu->rotate_other=0;
        int age_candidate=oldest && ready_wait_fair(current) &&
            current->scheduling.nice==oldest->scheduling.nice;
        uint64_t waiting=age_candidate?ready_wait_delay(cpu,oldest):0;
        int age_due=age_candidate && !waiting;
        int expired=current->scheduling.fair_slice_used>=kernel_sched_fair_slice(&current->scheduling);
        if(expired)current->scheduling.fair_slice_used=0;
        int order=grouped && head && !current->idle?
            kernel_cgroup_cpu_compare(normal,current,cpu->logical_id):0;
        int due=head && (order?order<0:current->ready_node.fair.key>=head->fair.key);
        if (refill || (head && (current->idle || voluntary || ((rotate||expired)&&due) ||
                     age_due || fair_preempts(normal,current,&cpu->runqueue)))) {
            if (current->idle) cpu->idle_context_saved=1;
            else {
                if (current->wait.ready_pending) __builtin_trap();
                __atomic_store_n(&current->state,KERNEL_THREAD_STATE_READY,__ATOMIC_RELAXED);
                current->wait.ready_pending=1;
                current->wait.ready_flags=SCHED_READY_LOCAL;
            }
            *selected=claim_next_locked(cpu,current,next);
        }
        if (!*selected) {
            /* No queue or owner change: reuse the age decision for its timer.
             * Resetting an expired slice changes the minimum execution time. */
            if (age_candidate && expired) waiting=ready_wait_delay(cpu,oldest);
            if (age_candidate && !waiting) waiting=1;
            *deadline=scheduler_deadline_with_wait_locked(cpu,waiting);
            return 1;
        }
    }
    *deadline=scheduler_deadline_locked(cpu);
    return 1;
}

int scheduler_select_queued_after_park_locked(struct kernel_cpu *cpu,
    struct kernel_task **selected,uint64_t *deadline)
{
    /* Reuse the commit lock for an idle handoff as well. Only a peer
     * with movable work needs the ordered pair of runqueue locks. */
    if (!cpu->runqueue.count) {
        for (struct kernel_cpu *other=__atomic_load_n(&scheduler.cpus,__ATOMIC_ACQUIRE);
             other;other=other->scheduler_next)
            if (other!=cpu && __atomic_load_n(&other->pullable_ready,__ATOMIC_RELAXED)) return 0;
    }
    return select_local_locked(cpu,cpu->current,1,0,0,0,selected,deadline);
}

int scheduler_select_local(int blocked,int rotate,int voluntary,struct kernel_task **selected,
                           uint64_t *deadline)
{
    struct kernel_cpu *cpu=kernel_cpu_current();
    struct kernel_task *current=cpu->current;
    *selected=0;
    if (cpu->preempt_depth) return 0;
    if (!blocked && !current->idle) balance_ordinary(cpu);
    int consumed=0;
    if (!blocked && current->idle) {
        (void)kernel_cpu_consume_schedule(cpu);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        consumed=1;
    }
    if ((blocked || current->idle) && !__atomic_load_n(&cpu->runqueue.count,__ATOMIC_RELAXED)) {
        int pulled=try_pull_ordinary(cpu,current,blocked,selected,deadline);
        if (pulled) return pulled>0;
    }
    {
        KERNEL_RAW_SCOPE(guard,kernel_run_lock(cpu));
        return select_local_locked(cpu,current,blocked,rotate,voluntary,consumed,selected,deadline);
    }
}
#endif

enum kernel_scheduler_status scheduler_reschedule(int rotate_other, int voluntary, int check_queues)
{
    /* 调用者保持IRQ关闭；CPU借用在切换前结束，不跨睡眠或恢复点。 */
    struct kernel_cpu *cpu = kernel_cpu_current();
    uint64_t deadline;
#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
    /* With IRQs masked on UP, the running task and empty queue stay owned
     * through accounting and the external-deadline snapshot. */
    if (voluntary && !kernel_cgroup_cpu_active() && !scheduler.runqueue.count && !scheduler.runqueue.dl_throttled &&
        !cpu->preempt_depth && cpu->current!=cpu->idle && !cpu->current->scheduling.priority &&
        !cpu->current->sched_deadline && !cpu->rotate_other && !kernel_cpu_schedule_requested(cpu)) {
        account_cpu(cpu,kernel_time_raw_ns());
        struct kernel_sched_policy *policy=&cpu->current->scheduling;
        if(policy->fair_slice_used>=kernel_sched_fair_slice(policy))policy->fair_slice_used=0;
        deadline=event_deadline_locked(cpu,0);
        if(deadline!=cpu->timer_deadline)scheduler_arm_timer(deadline);
        return KERNEL_SCHEDULER_STATUS_OK;
    }
#endif
#if BOAROS_USER_SMP
    struct kernel_task *old=cpu->current,*local;
    if (check_queues && BOAROS_LOCK_DEBUG && !cpu->preempt_depth && !old->idle)
        balance_ordinary(cpu);
    if ((!check_queues || !BOAROS_LOCK_DEBUG) && scheduler_select_local(0,rotate_other,voluntary,&local,&deadline)) {
        scheduler_arm_timer(deadline);
        return local?scheduler_switch_claimed(old,local):KERNEL_SCHEDULER_STATUS_OK;
    }
#endif
    if (cpu->preempt_depth) {
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            KERNEL_RUN_SET(runs);
            if (BOAROS_LOCK_DEBUG && check_queues) {
                enum kernel_scheduler_status status = validate_queues_locked();
                if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
            }
            scheduler_account_runtime_locked();
            deadline = event_deadline_locked(cpu,0);
        }
        if (voluntary) __builtin_trap();
        kernel_cpu_request_schedule(cpu);
        cpu->rotate_other |= rotate_other != 0;
        scheduler_arm_timer(deadline);
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    struct kernel_task *current = cpu->current;
    struct kernel_task *selected;
    {
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    KERNEL_RUN_SET(runs);
    if (BOAROS_LOCK_DEBUG && check_queues) {
        enum kernel_scheduler_status status = validate_queues_locked();
        if (status != KERNEL_SCHEDULER_STATUS_OK) return status;
    }
    unsigned request=kernel_cpu_consume_schedule(cpu);
#if BOAROS_MAX_CPUS == 1
    if (request & SCHED_REAP_ON_RETURN) scheduler_wake_local_cleanup_locked();
#endif
    cpu->timer_rearm_ns = 0;
    rotate_other |= cpu->rotate_other;
    cpu->rotate_other = 0;
    scheduler_account_runtime_locked();
#if BOAROS_USER_SMP
    if (current->user_slice_expired && !current->user_service) {
        voluntary=1;
        current->user_slice_expired=0;
    }
#endif
    int throttled = is_rt(current) && !rt_eligible(cpu);
    uint64_t group_refill=kernel_cgroup_cpu_active()?
        kernel_cgroup_cpu_throttled(current,kernel_time_raw_ns()):0;
    if(group_refill)throttled=1;
    if(current->sched_deadline && !__atomic_load_n(&current->terminate_requested,__ATOMIC_RELAXED)) {
        if(voluntary)current->sched_deadline->remaining=0;
        throttled=!current->sched_deadline->remaining;
    }
    int expired = current != cpu->idle && kernel_sched_policy_expired(&current->scheduling);
#if BOAROS_USER_SMP
    /* 片尾先归还逻辑资格，再选择同级后继，不能用旧保留者过滤掉它。 */
    if (expired || throttled || voluntary) {
        scheduler_user_reservation_release_locked(current);
        if (current->user_service && expired) current->user_slice_expired=1;
    }
#endif
    struct kernel_task *next = ready_best_locked();
    int offer=BOAROS_MAX_CPUS==1 && (request & KERNEL_CPU_RESCHED_READ) && current->arch.user_mode;
    struct kernel_task *oldest=ready_wait_head(cpu,next,0,offer);
    int higher = next && (ready_wait_preempts(cpu,oldest,offer) || current == cpu->idle ||
                         next->scheduling.priority > current->scheduling.priority ||
                         fair_preempts(next,current,cpu_queue(cpu)));
    if(next && next->sched_deadline && current->sched_deadline)
        higher=next->sched_deadline->absolute<current->sched_deadline->absolute;
    int fair_expired=!current->scheduling.priority && current->scheduling.fair_slice_used>=kernel_sched_fair_slice(&current->scheduling);
    if(fair_expired)current->scheduling.fair_slice_used=0;
    int group_order=kernel_cgroup_cpu_active() && next && !current->idle &&
        !current->scheduling.priority && !next->scheduling.priority?
        kernel_cgroup_cpu_compare(next,current,kernel_cgroup_cpu_number(cpu)):0;
    int rotate=voluntary||expired||((rotate_other||fair_expired)&&!current->scheduling.priority&&next&&
        (group_order?group_order<0:current->ready_node.fair.key>=next->ready_node.fair.key));
    /* 当前任务尚未入队；yield/片尾只可轮转同级，不能把低优先级当成替代者。 */
    int same_priority = next && next->scheduling.priority == current->scheduling.priority;
    int disallowed = 0;
#if BOAROS_MAX_CPUS > 1
    disallowed = !current->idle &&
        !(effective_cpu_mask(current) & (1U << cpu->logical_id));
#endif
#if BOAROS_USER_SMP
    int service_preempt=is_rt_service(next) && !is_rt_service(current);
    if (is_rt_service(current) && next && !is_rt_service(next)) higher=0;
    disallowed |= !current->idle && user_reserved_out_locked(cpu,current);
    if (service_preempt && current->arch.user_mode && !rotate && !throttled)
        reserve_user_locked(current,cpu);
#else
    int service_preempt=0;
#endif
    if (expired) kernel_sched_policy_rotate(&current->scheduling);
    if (!disallowed && !service_preempt && !throttled && !higher && !(rotate && same_priority)) {
        deadline = scheduler_deadline_locked(cpu);
#if BOAROS_USER_SMP
        kernel_run_set_release(&runs);
#endif
        kernel_raw_lock_release(&guard);
        if (deadline != cpu->timer_deadline)
            scheduler_arm_timer(deadline);
        return KERNEL_SCHEDULER_STATUS_OK;
    }
    if (current != cpu->idle) {
        current->state = KERNEL_THREAD_STATE_READY;
        /* 高优先级抢占/节流保留同级队首；普通迁移在目标核排队，
         * 不能让反复进入CPU0的短查询越过已就绪的I/O执行者。 */
        if (current->wait.ready_pending) __builtin_trap();
        current->wait.ready_pending = 1;
        current->wait.ready_flags = (!rotate &&
            !(disallowed && current->scheduling.policy==KERNEL_SCHED_OTHER)) ? SCHED_READY_HEAD : 0;
#if BOAROS_MAX_CPUS > 1
        if (!disallowed) current->wait.ready_flags |= SCHED_READY_LOCAL;
#endif
    } else cpu->idle_context_saved = 1U;
    selected = claim_next_locked(cpu,current,ready_wait_pick(cpu,next,oldest,0));
    /* The old stack still owns its READY task until switch completion. */
    if(group_refill)note_cgroup_refill(cpu_queue(cpu),group_refill);
    deadline = scheduler_deadline_locked(cpu);
    }
    if (!selected) __builtin_trap();
    scheduler_arm_timer(deadline);
    return scheduler_switch_claimed(current, selected);
}

void kernel_scheduler_prepare_idle_return(void)
{
    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED ||
        kernel_cpu_current()->current != kernel_cpu_current()->idle || !kernel_cpu_schedule_requested(kernel_cpu_current())) return;
    /* 仅空闲栈是 IRQ 返回的内核抢占点；启动/清理持锁期间继续延后。 */
    if (kernel_cpu_current()->idle->io_context.locks || kernel_cpu_current()->idle->io_context.backend_depth) return;
    if (scheduler_reschedule(0, 0, 0) != KERNEL_SCHEDULER_STATUS_OK) __builtin_trap();
}

static struct kernel_task *sched_target(struct kernel_task *caller, int32_t pid)
{
    struct kernel_task *task = pid ? process_find_identity_in(pid, KERNEL_PID_TID, process_pid_active(caller)) : caller;
    return task && task->accounted && task->arch.user_mode && task->tid_owned ? task : 0;
}

static int sched_owner_locked(const struct kernel_task *caller,const struct kernel_task *target)
{
    const struct kernel_credentials *from=kernel_credentials_task_locked(caller),
        *to=kernel_credentials_task_locked(target);
    return from->euid==to->uid || from->euid==to->euid ||
        kernel_credentials_capable(from,KERNEL_CAP_SYS_NICE);
}

int kernel_task_affinity_get(struct kernel_task *caller, int32_t pid, uint64_t *mask)
{
    if (pid < 0) return -KERNEL_ESRCH;
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    struct kernel_task *task = sched_target(caller, pid);
    if (!task) return -KERNEL_ESRCH;
#if BOAROS_USER_SMP
    *mask = task->cpu_mask ? task->cpu_mask : online_user_mask_locked();
#else
    *mask = 1;
#endif
    return 0;
}

int kernel_task_affinity_set(struct kernel_task *caller, int32_t pid, uint64_t mask)
{
    if (pid < 0) return -KERNEL_ESRCH;
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    struct kernel_task *task = sched_target(caller, pid);
    if (!task) return -KERNEL_ESRCH;
    if(!sched_owner_locked(caller,task))return -KERNEL_EPERM;
    uint32_t available = 1;
#if BOAROS_USER_SMP
    available = online_user_mask_locked();
#endif
    uint32_t requested = (uint32_t)(mask & available);
    if (!requested) return -KERNEL_EINVAL;
#if BOAROS_USER_SMP
    if (task->cpu_mask != requested) {
        KERNEL_RUN_SET(runs);
        struct kernel_sched_deadline *dl=task->sched_deadline;
        struct kernel_cpu *home=NULL;
        if(dl && !(requested&(1U<<dl->home->logical_id))) {
            home=dl_select_home(task,requested,dl->reservation);
            if(!home)return -KERNEL_EBUSY;
        }
        int queued = task->ready_node.queued;
        if (queued) ready_remove_locked(task);
        if(home) {
            cpu_queue(dl->home)->dl_reserved-=dl->reservation;
            cpu_queue(home)->dl_reserved+=dl->reservation;
            dl->home=home;
        }
        if (task->reservation_cpu && !(requested & (1U << task->reservation_cpu->logical_id)))
            scheduler_user_reservation_release_locked(task);
        task->cpu_mask = requested;
        if (queued) ready_enqueue_locked(task, 0);
        if (task->wait.on_cpu) {
            kernel_cpu_request_schedule(task->cpu);
            if (is_rt(task)) ready_notify_rt_locked(task->cpu);
        }
    }
#endif
    return 0;
}

/* Slice usage and RR time remaining belong to the run queue. Only policy
 * settings are exported to a syscall or inherited by a new task. */
void scheduler_policy_snapshot_locked(const struct kernel_task *task,
                                      struct kernel_sched_policy *out)
{
    *out = (struct kernel_sched_policy){
        .policy = task->scheduling.policy,
        .priority = scheduler_base_priority(task),
        .nice = task->scheduling.nice,
        .reset_on_fork = task->scheduling.reset_on_fork,
        .fair_slice_ns = task->scheduling.fair_slice_ns,
    };
}

int kernel_task_sched_get(struct kernel_task *caller, int32_t pid,
                           struct kernel_sched_policy *state,struct kernel_sched_attr *deadline)
{
    if (pid < 0) return -KERNEL_EINVAL;
    int result = -KERNEL_ESRCH;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        struct kernel_task *task = sched_target(caller, pid);
        if (task) {
            scheduler_policy_snapshot_locked(task,state);
            if(deadline && task->sched_deadline) {
                deadline->runtime=task->sched_deadline->runtime;
                deadline->deadline=task->sched_deadline->deadline;
                deadline->period=task->sched_deadline->period;
            }
            result=0;
        }
    }
    return result;
}

static void boost_count_change(struct kernel_sched_runqueue *queue,int add)
{
    if(add)queue->boosted++;
    else {if(!queue->boosted)__builtin_trap();queue->boosted--;}
}
void scheduler_pi_priority_locked(struct kernel_task *task,unsigned base,unsigned inherited)
{
    struct kernel_cpu *caller=kernel_cpu_current();
    if(!kernel_raw_lock_owned(&kernel_wait_domain) ||
       !task || base>99 || inherited>99)__builtin_trap();
    if(task->sched_deadline)return;
    KERNEL_RUN_SET(runs);
    unsigned priority=base>inherited?base:inherited;
    unsigned saved=priority>base?base+1U:0;
    int old=task->scheduling.priority,move=priority!=(unsigned)old;
    int changed_boost=!!saved!=!!task->pi_base_priority;
    if(!move && saved==task->pi_base_priority)return;
    /* 未改变实际执行优先级时，owner交接不产生新的CPU记账边界。 */
    if(move && task->wait.on_cpu) {
        if(!task->cpu)__builtin_trap();
        if(task->cpu->current==task)account_cpu(task->cpu,kernel_time_raw_ns());
    }
    int queued=task->ready_node.queued;
#if BOAROS_MAX_CPUS > 1
    struct kernel_cpu *ready_owner=task->ready_cpu;
#endif
    if(move && queued)ready_remove_locked(task);
#if BOAROS_USER_SMP
    struct kernel_cpu *reservation=task->reservation_cpu;
    if(move && reservation)scheduler_user_reservation_release_locked(task);
#endif
    /* 只改变基础值而实际优先级相同时，保持同级FIFO位置。 */
    if(!move && changed_boost) {
        if (queued) boost_count_change(
#if BOAROS_MAX_CPUS > 1
            ready_queue(task,ready_owner),
#else
            &scheduler.runqueue,
#endif
            saved!=0);
#if BOAROS_USER_SMP
        if(reservation)boost_count_change(&reservation->user_reservations,saved!=0);
#endif
    }
    task->pi_base_priority=saved;
    kernel_sched_publish_priority(&task->scheduling,(int)priority,task->scheduling.nice);
#if BOAROS_USER_SMP
    if(move && reservation && priority) {
        task->reservation_cpu=reservation;
        enqueue_task(&reservation->user_reservations,&task->reservation_node,task,priority<(unsigned)old);
    }
#endif
    if(move && queued)ready_enqueue_at_locked(task,priority<(unsigned)old
#if BOAROS_MAX_CPUS > 1
        ,ready_owner
#endif
        );
#if BOAROS_MAX_CPUS > 1
    if (changed_boost && queued) {
        kernel_cpu_request_schedule(ready_owner);
        if (!move) {
            if (task->ready_node.priority && ready_queue(task,ready_owner)==&ready_owner->runqueue)
                ready_rt_eligibility_locked(task);
            ready_notify_rt_locked(ready_owner);
        }
    }
#else
    if (changed_boost && queued) kernel_cpu_request_schedule(task->cpu?task->cpu:caller);
#endif
    if((move || changed_boost) && task->wait.on_cpu) {
        struct kernel_cpu *owner=task->cpu?task->cpu:caller;
        kernel_cpu_request_schedule(owner);
#if BOAROS_MAX_CPUS > 1
        ready_notify_rt_locked(owner);
#endif
    }
}

static int nice_reduction_allowed(struct kernel_task *target,int nice)
{ return (uint64_t)(20-nice)<=target->limits->values[KERNEL_RLIMIT_NICE].current; }

/* Effective priority alone changes index membership. The PI updater owns
 * removal and RT head/tail placement; saved nice changes neither an RT FIFO
 * position nor a READY fair node's virtual-runtime key. */
uint64_t kernel_task_timerslack_get(const struct kernel_task *task)
{
    return __atomic_load_n(&task->timer_slack_ns, __ATOMIC_RELAXED);
}

void kernel_task_timerslack_set_locked(struct kernel_task *task, uint64_t ns)
{
    int policy = task->scheduling.policy;
    if (policy == KERNEL_SCHED_FIFO || policy == KERNEL_SCHED_RR || policy == KERNEL_SCHED_DEADLINE)
        ns = 0;
    else if (!ns)
        ns = task->default_timer_slack_ns;
    __atomic_store_n(&task->timer_slack_ns, ns, __ATOMIC_RELAXED);
}

void kernel_task_timerslack_set(struct kernel_task *task, uint64_t ns)
{
#if BOAROS_MAX_CPUS > 1
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
#else
    KERNEL_IRQ_SCOPE(guard);
#endif
    kernel_task_timerslack_set_locked(task, ns);
}

static void sched_commit_locked(struct kernel_task *task,const struct kernel_sched_policy *updated)
{
    int parameters_changed=task->scheduling.policy!=updated->policy || task->scheduling.nice!=updated->nice ||
        scheduler_base_priority(task)!=(unsigned)updated->priority;
    int slice_changed=task->scheduling.fair_slice_ns!=updated->fair_slice_ns;
    if(!parameters_changed && !slice_changed) {
        task->scheduling.reset_on_fork=updated->reset_on_fork;return;
    }
    if(task->wait.on_cpu && task->cpu) {
        if(task->cpu->current==task)account_cpu(task->cpu,kernel_time_raw_ns());
        else if(task->cpu->accounting_owner==task)
            scheduler_fair_account(task,scheduler_cpu_execution_ns(task->cpu,task));
    }
    int weight_changed=task->scheduling.nice!=updated->nice || task->scheduling.policy!=updated->policy;
    if(parameters_changed) {
        kernel_sched_publish_priority(&task->scheduling,task->scheduling.priority,updated->nice);
        if(task->pi_owned||task->pi_request)kernel_futex_pi_recalculate_locked(task,updated->priority);
        else scheduler_pi_priority_locked(task,(unsigned)updated->priority,0);
    }
    if(weight_changed)task->scheduling.fair_remainder=0;
    task->scheduling.policy=updated->policy;
    if (parameters_changed)
        kernel_task_timerslack_set_locked(task, kernel_task_timerslack_get(task));
    if (weight_changed && task->ready_node.queued && !task->ready_node.priority) {
        struct kernel_sched_runqueue *queue=
#if BOAROS_MAX_CPUS > 1
            ready_queue(task,task->ready_cpu);
#else
            &scheduler.runqueue;
#endif
        ready_wait_remove(queue,task);
        ready_wait_append(queue,task);
    }
#if BOAROS_USER_SMP
    if (task->ready_node.queued && !task->ready_node.priority) {
        struct kernel_sched_runqueue *queue=ready_queue(task,task->ready_cpu);
        unsigned weight=kernel_sched_weight(&task->scheduling);
        queue->fair_weight=queue->fair_weight-task->ready_node.fair_weight+weight;
        task->ready_node.fair_weight=weight;
    }
#endif
    task->scheduling.reset_on_fork=updated->reset_on_fork;
    /* The old execution interval was charged above; changing a request does
     * not replenish its consumed slice or move a queued/PI-boosted task. */
    task->scheduling.fair_slice_ns=updated->fair_slice_ns;
    if(updated->policy==KERNEL_SCHED_RR && !task->scheduling.rr_remaining_ns)
        task->scheduling.rr_remaining_ns=kernel_sched_rr_slice_ns();
    struct kernel_cpu *cpu=task->cpu?task->cpu:kernel_cpu_current();
#if BOAROS_MAX_CPUS > 1
    if(task->ready_node.queued)cpu=task->ready_cpu;
#endif
    kernel_cpu_request_schedule(cpu);
}
static int sched_permission_locked(struct kernel_task *caller,struct kernel_task *task,
    const struct kernel_sched_policy *updated)
{
    if(kernel_credentials_capable(kernel_credentials_task_locked(caller),KERNEL_CAP_SYS_NICE))return 0;
    if(task->sched_deadline)return -KERNEL_EPERM;
    uint64_t rtprio=task->limits->values[KERNEL_RLIMIT_RTPRIO].current;
    if(!sched_owner_locked(caller,task) ||
        (updated->priority && ((updated->policy!=task->scheduling.policy && !rtprio) ||
         ((unsigned)updated->priority>scheduler_base_priority(task) && (uint64_t)updated->priority>rtprio))) ||
        (!updated->priority && updated->nice<task->scheduling.nice && !nice_reduction_allowed(task,updated->nice)) ||
        (task->scheduling.policy==KERNEL_SCHED_IDLE && updated->policy!=KERNEL_SCHED_IDLE &&
            !nice_reduction_allowed(task,task->scheduling.nice)) ||
        (task->scheduling.reset_on_fork&&!updated->reset_on_fork))return -KERNEL_EPERM;
    return 0;
}

static void dl_settle_running(struct kernel_task *task)
{
    struct kernel_cpu *cpu=task->cpu;
    if(!task->wait.on_cpu || !cpu)return;
    if(cpu->current==task)account_cpu(cpu,kernel_time_raw_ns());
    else if(cpu->accounting_owner==task)
        scheduler_fair_account(task,scheduler_cpu_execution_ns(cpu,task));
}

/* Called by setters only. Changing away from the class retires its owner
 * outside scheduler protection, even if the target is between stacks. */
static struct kernel_sched_deadline *dl_leave_locked(struct kernel_task *task,
    const struct kernel_sched_policy *updated)
{
    struct kernel_sched_deadline *old=task->sched_deadline;
    if(!old){sched_commit_locked(task,updated);return NULL;}
    dl_settle_running(task);
    int queued=task->ready_node.queued;
    if(queued)ready_remove_locked(task);
    scheduler_dl_exit_locked(task);
    task->sched_deadline=NULL;
    task->scheduling.policy=KERNEL_SCHED_OTHER;
    kernel_sched_publish_priority(&task->scheduling,0,task->scheduling.nice);
    task->fair_queue=NULL;
    task->ready_node.fair=(struct kernel_avl_node){0};
    task->fair_sleep_floor=0;
    if(task->pi_owned || task->pi_request)kernel_futex_pi_recalculate_locked(task,updated->priority);
    sched_commit_locked(task,updated);
    kernel_task_timerslack_set_locked(task,kernel_task_timerslack_get(task));
    if(queued)ready_enqueue_locked(task,0);
    if(task->wait.on_cpu)kernel_cpu_request_schedule(task->cpu);
    return old;
}

static int dl_enter_locked(struct kernel_task *caller,struct kernel_task *task,
    const struct kernel_sched_attr *attr,struct kernel_sched_deadline **prepared)
{
    struct kernel_sched_deadline *old=task->sched_deadline;
    uint64_t period=attr->period?attr->period:attr->deadline;
    if(attr->priority || attr->runtime<1024 || attr->runtime>attr->deadline ||
        attr->deadline>period || period<100000 || period>4194304000ULL)return -KERNEL_EINVAL;
    if(!kernel_credentials_capable(kernel_credentials_task_locked(caller),KERNEL_CAP_SYS_NICE))
        return -KERNEL_EPERM;
    if(!task->arch.user_mode || task->retirement || task->terminate_requested ||
       task->state==KERNEL_THREAD_STATE_EXITED || task->state==KERNEL_THREAD_STATE_ZOMBIE ||
       task->state==KERNEL_THREAD_STATE_GROUP_DEAD || task->pi_owned || task->pi_request)
        return -KERNEL_EBUSY;
    /* KEEP_POLICY retains the fork rule even when the reservation changes. */
    unsigned reset_on_fork=(attr->flags&8U)?task->scheduling.reset_on_fork:!!(attr->flags&1U);
    if(old && old->runtime==attr->runtime && old->deadline==attr->deadline && old->period==period) {
        task->scheduling.reset_on_fork=reset_on_fork;
        return 0;
    }
    if(!old && !*prepared)return -KERNEL_ENOMEM;
    /* For constrained deadlines use density. It is a sufficient admission
     * test for EDF on one CPU, including tasks whose deadline is < period. */
    uint32_t bandwidth=(attr->runtime*DL_BW_ONE+attr->deadline-1)/attr->deadline;
    uint32_t mask=1;
#if BOAROS_USER_SMP
    mask=task->cpu_mask?task->cpu_mask:online_user_mask_locked();
#endif
    struct kernel_cpu *home=dl_select_home(task,mask,bandwidth);
    if(!home)return -KERNEL_EBUSY;
    dl_settle_running(task);
    int queued=task->ready_node.queued;
    if(queued)ready_remove_locked(task);
    scheduler_user_reservation_release_locked(task);
    struct kernel_sched_deadline *dl=old;
    if(old)scheduler_dl_exit_locked(task);
    else {dl=*prepared;*prepared=NULL;}
    *dl=(struct kernel_sched_deadline){.home=home,.runtime=attr->runtime,
        .deadline=attr->deadline,.period=period,.reservation=bandwidth};
    dl_activate(dl,kernel_time_raw_ns());
    cpu_queue(home)->dl_reserved+=bandwidth;
    task->sched_deadline=dl;
    task->scheduling.policy=KERNEL_SCHED_DEADLINE;
    task->scheduling.reset_on_fork=reset_on_fork;
    kernel_sched_publish_priority(&task->scheduling,KERNEL_SCHED_DL_READY,task->scheduling.nice);
    kernel_task_timerslack_set_locked(task,kernel_task_timerslack_get(task));
    if(queued)ready_enqueue_locked(task,0);
    if(task->wait.on_cpu)kernel_cpu_request_schedule(task->cpu);
    return 0;
}

int kernel_task_sched_set(struct kernel_task *caller,int32_t pid,int policy,int priority,int keep_policy)
{
    if(pid<0)return -KERNEL_EINVAL;
    int result=-KERNEL_ESRCH;
    struct kernel_sched_deadline *retired=NULL;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_task *task=sched_target(caller,pid);
        if(task) {
            KERNEL_RUN_SET(runs);
            struct kernel_sched_policy updated=task->scheduling;
            updated.priority=(int)scheduler_base_priority(task);
            result=kernel_sched_policy_set(&updated,policy,priority,keep_policy);
            if(!result)result=sched_permission_locked(caller,task,&updated);
            if(!result)retired=dl_leave_locked(task,&updated);
        }
    }
    if(retired)kernel_heap_release(&scheduler.identity_heap,retired);
    if(!result)scheduler_rearm_timer();
    return result;
}
int kernel_task_sched_setattr(struct kernel_task *caller,int32_t pid,const struct kernel_sched_attr *input)
{
    if(pid<0)return -KERNEL_EINVAL;
    int result=-KERNEL_ESRCH;
    struct kernel_sched_deadline *prepared=NULL,*retired=NULL;
    if(input->policy==KERNEL_SCHED_DEADLINE && !(input->flags&8U))
        (void)kernel_heap_allocate(&scheduler.identity_heap,sizeof(*prepared),(void **)&prepared);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_task *task=sched_target(caller,pid);
        if(task) {
            KERNEL_RUN_SET(runs);
            struct kernel_sched_attr attr=*input;
            int policy=(attr.flags&8U)?task->scheduling.policy:(int)attr.policy;
            if(attr.flags&16U) {
                if(task->sched_deadline) {
                    attr.priority=0;
                    attr.runtime=task->sched_deadline->runtime;
                    attr.deadline=task->sched_deadline->deadline;
                    attr.period=task->sched_deadline->period;
                } else if(task->scheduling.policy==KERNEL_SCHED_FIFO || task->scheduling.policy==KERNEL_SCHED_RR)
                    attr.priority=scheduler_base_priority(task);
                else {attr.nice=task->scheduling.nice;attr.runtime=task->scheduling.fair_slice_ns;}
            }
            if(attr.flags&~UINT64_C(0x7f))result=-KERNEL_EINVAL;
            else if(attr.flags&0x66U)result=-KERNEL_ENOTSUP;
            else if(policy==KERNEL_SCHED_DEADLINE)result=dl_enter_locked(caller,task,&attr,&prepared);
            else if(policy==7)result=-KERNEL_ENOTSUP;
            else if(policy!=0&&policy!=1&&policy!=2&&policy!=3&&policy!=5)result=-KERNEL_EINVAL;
            else if(attr.priority>99)result=-KERNEL_EINVAL;
            else {
                struct kernel_sched_policy updated=task->scheduling;
                updated.priority=(int)scheduler_base_priority(task);
                int requested=policy|((attr.flags&1U)?KERNEL_SCHED_RESET_ON_FORK:0);
                result=kernel_sched_policy_set(&updated,requested,(int)attr.priority,(attr.flags&8U)!=0);
                if(policy!=KERNEL_SCHED_FIFO && policy!=KERNEL_SCHED_RR) {
                    updated.nice=attr.nice;
                    uint64_t slice=attr.runtime;
                    if(slice && slice<KERNEL_SCHED_FAIR_MIN_NS)slice=KERNEL_SCHED_FAIR_MIN_NS;
                    if(slice>KERNEL_SCHED_FAIR_MAX_NS)slice=KERNEL_SCHED_FAIR_MAX_NS;
                    updated.fair_slice_ns=(uint32_t)slice;
                }
                if(!result)result=sched_permission_locked(caller,task,&updated);
                if(!result && (attr.flags&16U)) {
                    unsigned reset=updated.reset_on_fork;
                    updated=task->scheduling;updated.priority=(int)scheduler_base_priority(task);
                    updated.reset_on_fork=reset;
                }
                if(!result && updated.policy!=KERNEL_SCHED_DEADLINE)retired=dl_leave_locked(task,&updated);
            }
        }
    }
    if(prepared)kernel_heap_release(&scheduler.identity_heap,prepared);
    if(retired)kernel_heap_release(&scheduler.identity_heap,retired);
    if(!result)scheduler_rearm_timer();
    return result;
}

static int priority_one_locked(struct kernel_task *caller,struct kernel_task *task,int nice)
{
    if(!sched_owner_locked(caller,task))return -KERNEL_EPERM;
    if(nice<task->scheduling.nice && !nice_reduction_allowed(task,nice) &&
        !kernel_credentials_capable(kernel_credentials_task_locked(caller),KERNEL_CAP_SYS_NICE))
        return -KERNEL_EACCES;
    KERNEL_RUN_SET(runs);
    if(task->sched_deadline) {
        kernel_sched_publish_priority(&task->scheduling,KERNEL_SCHED_DL_READY,nice);
        return 0;
    }
    struct kernel_sched_policy updated=task->scheduling;
    updated.priority=(int)scheduler_base_priority(task);updated.nice=nice;
    sched_commit_locked(task,&updated);return 0;
}
int64_t kernel_task_priority(struct kernel_task *caller,int setting,int32_t which,int32_t who,int32_t nice)
{
    if(which<0||which>2)return -KERNEL_EINVAL;
    if(nice < -20)nice=-20;
    if(nice>19)nice=19;
    if(which==0) {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        struct kernel_task *task=who>0?sched_target(caller,who):who?0:caller;
        if(!task)return -KERNEL_ESRCH;
        return setting?priority_one_locked(caller,task,nice):20-task->scheduling.nice;
    }
    struct kernel_pid *group __attribute__((cleanup(kernel_task_identity_end)))=0;
    uint32_t uid;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        uid=who?(uint32_t)who:kernel_credentials_task_locked(caller)->uid;
        if(which==1) {
            group=who>0?kernel_pid_find(process_pid_active(caller),who):who?0:process_identity(caller,KERNEL_PID_PGID);
            if(!group)return -KERNEL_ESRCH;
            kernel_pid_get(group);
        }
    }
    int result=-KERNEL_ESRCH;
    struct scheduler_task_cursor cursor;scheduler_task_cursor_begin(&cursor);
    while(cursor.task) {
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            struct kernel_task *task=cursor.task;
            if(task->arch.user_mode && task->tid_owned && !task->retirement &&
                (which==1?process_identity(task,KERNEL_PID_PGID)==group:
                 kernel_credentials_task_locked(task)->uid==uid &&
                 kernel_pid_number_in(process_identity(task,KERNEL_PID_TID),process_pid_active(caller)))) {
                if(setting) {
                    int error=priority_one_locked(caller,task,nice);
                    if(error)result=error;else if(result==-KERNEL_ESRCH)result=0;
                } else {
                    int value=20-task->scheduling.nice;if(value>result)result=value;
                }
            }
        }
        scheduler_task_cursor_next(&cursor);
    }
    scheduler_task_cursor_end(&cursor);return result;
}

void kernel_scheduler_rt_bandwidth_get(int64_t *period_us, int64_t *runtime_us)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED) {
        *period_us = 1000000; *runtime_us = 950000;
    } else {
        *period_us = (int64_t)(scheduler.rt_configuration.period_ns / 1000U);
        *runtime_us = scheduler.rt_configuration.runtime_ns < 0 ? -1 :
                      scheduler.rt_configuration.runtime_ns / 1000;
    }
}

int kernel_scheduler_rt_bandwidth_set(int runtime_field, int64_t value)
{
    uintptr_t irq = arch_interrupt_save();
    if (scheduler.initialized != KERNEL_SCHEDULER_INITIALIZED) {
        arch_interrupt_restore(irq); return -KERNEL_EAGAIN;
    }
    int result;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        KERNEL_RUN_SET(runs);
        uint64_t now = kernel_time_raw_ns();
        uint64_t old_period = scheduler.rt_configuration.period_ns;
        for (struct kernel_cpu *cpu = scheduler.cpus; cpu; cpu = cpu->scheduler_next)
#if BOAROS_MAX_CPUS > 1
            if (!cpu->logical_id || kernel_cpu_online(cpu))
#endif
            account_cpu(cpu, now);
        struct kernel_rt_bandwidth proposed = {
            .period_ns = scheduler.rt_configuration.period_ns,
            .runtime_ns = scheduler.rt_configuration.runtime_ns,
            .period_start_ns = now, .last_account_ns = now
        };
        result = kernel_rt_bandwidth_set(&proposed, runtime_field, value, now, 0);
        if(!result && proposed.runtime_ns>=0) {
            uint32_t limit=dl_limit(proposed.period_ns,proposed.runtime_ns);
            for(struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next)
                if(cpu_queue(cpu)->dl_reserved>limit){result=-KERNEL_EBUSY;break;}
        }
        if (!result) scheduler.rt_configuration = (struct kernel_rt_configuration){
            .period_ns = proposed.period_ns, .runtime_ns = proposed.runtime_ns };
        if (!result) {
            for (struct kernel_cpu *cpu = scheduler.cpus; cpu; cpu = cpu->scheduler_next) {
#if BOAROS_MAX_CPUS > 1
                if (cpu->logical_id && !kernel_cpu_online(cpu)) continue;
#endif
                cpu->rt_bandwidth.period_ns = scheduler.rt_configuration.period_ns;
                cpu->rt_bandwidth.runtime_ns = scheduler.rt_configuration.runtime_ns;
                /* 改配置不赠送预算；只有周期长度变化才重建周期起点。 */
                if (old_period != scheduler.rt_configuration.period_ns)
                    cpu->rt_bandwidth.period_start_ns = now;
                kernel_cpu_request_schedule(cpu);
#if BOAROS_MAX_CPUS > 1
                if (cpu != kernel_cpu_current()) kernel_cpu_notify(cpu, 2U);
#endif
            }
        }
    }
    if (!result) scheduler_rearm_timer();
    arch_interrupt_restore(irq);
    return result;
}

/* Linux 的 RT watchdog 每个全局 tick 至多记一次；跨核迁移不会把
 * 同一 tick 变成两份预算，普通 trap 与未启用限制的任务不进入索引。 */
void scheduler_rt_watchdog_locked(struct kernel_task *task,uint64_t stamp)
{
    if (!is_rt(task) || !task->arch.user_mode || !task->limits) return;
    const struct kernel_rlimit64 *limit=&task->limits->values[KERNEL_RLIMIT_RTTIME];
    uint64_t soft=limit->current,hard=limit->maximum;
    if (soft==KERNEL_RLIM_INFINITY) return;
    if (task->rttime_stamp!=stamp) {
        if (task->rttime_ticks!=UINT64_MAX) task->rttime_ticks++;
        task->rttime_stamp=stamp;
    }
    uint64_t usec_per_tick=UINT64_C(1000000)/KERNEL_TICKS_PER_SECOND;
    uint64_t earliest=soft<hard?soft:hard;
    uint64_t threshold=earliest/usec_per_tick+(earliest%usec_per_tick!=0);
    if (task->rttime_ticks>threshold &&
        !(__atomic_fetch_or(&task->resource_flags,KERNEL_RESOURCE_RTTIME_DUE,
                            __ATOMIC_RELAXED)&KERNEL_RESOURCE_RTTIME_DUE))
        scheduler_cpu_timer_update_locked(task,1);
}

unsigned scheduler_rt_limit_check_locked(struct kernel_task *task)
{
    if (!(__atomic_fetch_and(&task->resource_flags,~KERNEL_RESOURCE_RTTIME_DUE,
                            __ATOMIC_RELAXED)&KERNEL_RESOURCE_RTTIME_DUE)) return 0;
    struct kernel_rlimit64 *limit=&task->limits->values[KERNEL_RLIMIT_RTTIME];
    uint64_t soft=limit->current,hard=limit->maximum;
    unsigned fired=0;
    if (soft!=KERNEL_RLIM_INFINITY) {
        uint64_t usec_per_tick=UINT64_C(1000000)/KERNEL_TICKS_PER_SECOND;
        uint64_t ticks=task->rttime_ticks;
        uint64_t usec=ticks>UINT64_MAX/usec_per_tick?UINT64_MAX:ticks*usec_per_tick;
        if (hard!=KERNEL_RLIM_INFINITY && usec>=hard) fired=8U;
        else if (usec>=soft) {
            __atomic_store_n(&limit->current,soft+UINT64_C(1000000),__ATOMIC_RELAXED);
            fired=4U;
        }
    }
    scheduler_cpu_timer_update_locked(task,1);
    return fired;
}
