#include "private.h"
#include "../../fs/cgroup_internal.h"
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/task.h>
#include <kernel/signal.h>
#include <kernel/irq.h>
#include <kernel/heap.h>
#include <kernel/time.h>
#include <kernel/tick.h>
#include <kernel/swap.h>
#include <kernel/memory_cgroup.h>
#include <arch/mmu.h>

static struct kernel_cgroup *membership(const struct kernel_task *task)
{ return task->cgroup ? task->cgroup : kernel_cgroup_root(); }

struct kernel_namespace *kernel_cgroup_namespace_current(void)
{
    const struct kernel_task *task=kernel_task_current();
    return task?task->cgroup_namespace:NULL;
}

static int live(const struct kernel_task *task)
{
    return task->accounted && task->arch.user_mode && task->group_leader &&
        !task->proc_exiting && !task->retirement;
}

static struct kernel_task *representative(struct kernel_task *, int);

static struct kernel_cgroup *memory_group(const struct kernel_task *task)
{
    if(!task || !task->arch.user_mode)return NULL;
    struct kernel_cgroup *owner=task->cgroup;
    while(owner && owner->parent && !owner->memory_inode)owner=owner->parent;
    return owner && owner->parent?owner:NULL;
}

int kernel_cgroup_memory_contains(struct kernel_cgroup *root,struct kernel_cgroup *g)
{
    for(;g;g=g->parent)if(g==root)return 1;
    return 0;
}

int kernel_cgroup_has_dirty(struct kernel_cgroup *g)
{
    return __atomic_load_n(&g->memory_pages[CG_MEM_DIRTY],__ATOMIC_RELAXED) ||
           __atomic_load_n(&g->memory_pages[CG_MEM_WRITEBACK],__ATOMIC_RELAXED);
}

void kernel_cgroup_memory_event(struct kernel_cgroup *g,enum kernel_memory_event event)
{
    for(;g && g->parent;g=g->parent)
        __atomic_fetch_add(&g->memory_events[event],1,__ATOMIC_RELAXED);
}

static uint64_t demand(const struct kernel_cgroup *g,uint64_t usage,int low)
{
    if(!g->linked || !g->memory_inode)return 0;
    uint64_t setting=low?g->memory_low:g->memory_min;
    return usage<setting?usage:setting;
}

/* Use the same sibling demands throughout a sweep of the cache. Recomputing
 * after each eviction would shrink the first sibling's share merely because
 * its pages precede the others in the LRU. */
static void divide_protection(struct kernel_cgroup *parent,uint64_t hard,
    uint64_t soft,uint64_t epoch)
{
    uint64_t mins=0,lows=0;
    for(struct kernel_cgroup *c=parent->children;c;c=c->next) {
        uint64_t used=cgroup_resident_pages(c);
        c->effective_min=demand(c,used,0);
        c->effective_low=demand(c,used,1);
        mins+=c->effective_min;
        lows+=c->effective_low;
        c->protection_epoch=epoch;
    }
    /* The physical allocator indexes at most UINT32_MAX pages. */
    if(mins>hard || lows>soft)
        for(struct kernel_cgroup *c=parent->children;c;c=c->next) {
            if(mins>hard)c->effective_min=c->effective_min*hard/mins;
            if(lows>soft)c->effective_low=c->effective_low*soft/lows;
        }
}

static uint64_t reclaim_sequence;
uint64_t kernel_cgroup_reclaim_budget(struct kernel_cgroup *owner,
    struct kernel_memory_sweep *sweep,struct kernel_memory_scan *scan)
{
    struct kernel_cgroup *root=scan->root?:kernel_cgroup_root();
    if(!kernel_cgroup_memory_contains(root,owner))return 0;
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    struct kernel_cgroup *g=owner;
    if(!scan->id)scan->id=++reclaim_sequence;
    if(!sweep->id || sweep->root!=root->id || sweep->revision!=kernel_memory_revision) {
        sweep->id=++reclaim_sequence;
        sweep->root=root->id;
        sweep->revision=kernel_memory_revision;
    }
    struct kernel_cgroup *path=NULL;
    for(g=owner;g!=root;g=g->parent) {
        g->scan_child=path;
        path=g;
    }
    uint64_t hard=UINT64_MAX,soft=UINT64_MAX,left=UINT64_MAX;
    struct kernel_cgroup *below_low=NULL;
    while(path) {
        g=path;
        path=g->scan_child;
        g->scan_child=NULL;
        if(!g->linked || !g->memory_inode)continue;
        if(g->protection_epoch!=sweep->id)
            divide_protection(g->parent,hard,soft,sweep->id);
        hard=g->effective_min;
        soft=g->effective_low;
        uint64_t usage=cgroup_resident_pages(g);
        uint64_t floor=(!scan->fallback && soft>hard)?soft:hard;
        if(usage<=soft && soft)below_low=g;
        uint64_t extra=usage>floor?usage-floor:0;
        if(left>extra)left=extra;
    }
    if(left && scan->fallback && below_low) {
        /* Share the fallback batch across owners, even if a single inode
         * contains long adjacent runs belonging to different groups. */
        enum kernel_memory_class type=scan->type;
        uint64_t used=__atomic_load_n(&owner->memory_pages[type],__ATOMIC_RELAXED);
        if(owner->low_scan!=scan->id) {
            uint64_t total=__atomic_load_n(&root->memory_pages[type],__ATOMIC_RELAXED);
            uint64_t share=used;
            if(total && scan->target<total)share=(used*scan->target+total-1)/total;
            owner->low_floor=used-share;
            owner->low_scan=scan->id;
            kernel_cgroup_memory_event(below_low,CG_EVENT_LOW);
        }
        uint64_t extra=used>owner->low_floor?used-owner->low_floor:0;
        if(left>extra)left=extra;
    }
    return left;
}

static struct kernel_cgroup *reserve_memory_locked(struct kernel_cgroup *owner,
    uint64_t pages,unsigned references,enum kernel_memory_class type)
{
    bool high=false;
    for(struct kernel_cgroup *g=owner;g->parent;g=g->parent) {
        uint64_t used=cgroup_resident_pages(g);
        uint64_t limit=__atomic_load_n(&g->memory_limit,__ATOMIC_RELAXED);
        if(used>=limit || pages>limit-used)return g;
        if(used+pages>g->memory_high)high=true;
    }
    kernel_cgroup_memory_adjust(owner,type,pages);
    /* The caller may own MM or cache locks. Defer all reclaim until the
     * fault, system call or asynchronous readahead job has dropped them. */
    if(__builtin_expect(high,0)) {
        struct kernel_task *task=kernel_task_current();
        if(task && (!task->arch.user_mode || kernel_cgroup_memory_contains(owner,task->cgroup))) {
#if BOAROS_USER_SMP
            if(task->arch.user_mode && !task->memory_high_pages)
                __atomic_fetch_or(&task->user_return_pending,KERNEL_USER_RETURN_MEMORY_HIGH,__ATOMIC_RELEASE);
#endif
            uint64_t total=task->memory_high_pages+pages;
            task->memory_high_pages=total>UINT32_MAX?UINT32_MAX:total;
        }
    }
    if(__atomic_fetch_add(&owner->refs,references,__ATOMIC_RELAXED)>UINT32_MAX-references)
        __builtin_trap();
    return NULL;
}

static int charge_pages(struct physical_page_allocator *allocator,const uint64_t *addresses,
    unsigned count,unsigned order,enum kernel_memory_class type,struct kernel_cgroup *explicit_owner,
    int contiguous)
{
    if(!count)return 0;
    struct kernel_cgroup *owner;
    uint64_t pages=(uint64_t)count<<order;
    int stalled=0;
    for(;;) {
        struct kernel_cgroup *limit;
        {
            struct kernel_raw_guard guard __attribute__((cleanup(kernel_raw_scope_release)))={0};
            if(!kernel_raw_lock_owned(&kernel_wait_domain))kernel_raw_lock_acquire(&kernel_wait_domain,&guard);
            owner=explicit_owner?explicit_owner:memory_group(kernel_task_current());
            while(owner && owner->parent && (!owner->linked || !owner->memory_inode))owner=owner->parent;
            if(!owner || !owner->parent)return 0;
            limit=reserve_memory_locked(owner,pages,count,type);
            if(!limit)break;
            /* A base-page fault window is speculative. If it cannot fit,
             * the caller retries just the faulting page, which can reclaim
             * when necessary. Never evict pages to satisfy prepopulation. */
            if(type==CG_MEM_ANON && count>1)return -KERNEL_ENOMEM;
            if(stalled || pages>limit->memory_limit) {
                if(!explicit_owner)kernel_task_current()->oom_denied=1;
                return -KERNEL_ENOMEM;
            }
            kernel_cgroup_memory_event(limit,CG_EVENT_MAX);
            kernel_cgroup_get(limit);
        }
        /* Reclaim can sleep. A concurrent migration or limit update requires
         * a fresh admission check, including when another task freed pages. */
        uint64_t batch=(1024U*1024U)/BOAROS_PAGE_SIZE;
        if(batch<pages)batch=pages;
        stalled=!kernel_page_cache_reclaim_group(allocator,limit,batch);
        kernel_cgroup_memory_release(limit,0,type);
    }
    for(unsigned i=0;i<count;i++) {
        uint64_t physical=contiguous?*addresses+((uint64_t)i<<BOAROS_PAGE_SHIFT):addresses[i];
        physical_page_set_cgroup_owner(allocator,physical,owner,type);
    }
    return 0;
}

struct kernel_cgroup *kernel_cgroup_memory_owner(void)
{
    struct kernel_raw_guard guard __attribute__((cleanup(kernel_raw_scope_release)))={0};
    if(!kernel_raw_lock_owned(&kernel_wait_domain))kernel_raw_lock_acquire(&kernel_wait_domain,&guard);
    return kernel_cgroup_get(memory_group(kernel_task_current()));
}

int kernel_cgroup_memory_charge_owner(struct physical_page_allocator *allocator,const uint64_t *addresses,
    unsigned count,struct kernel_cgroup *owner,int contiguous)
{
    return owner?charge_pages(allocator,addresses,count,0,CG_MEM_CACHE,owner,contiguous):0;
}

int kernel_cgroup_memory_charge(struct physical_page_allocator *allocator,const uint64_t *addresses,
    unsigned count,unsigned order,enum kernel_memory_class type)
{
    return charge_pages(allocator,addresses,count,order,type,NULL,0);
}

static bool fair_group_task(const struct kernel_task *task)
{return task && !task->idle && !task->scheduling.priority && !task->sched_deadline;}

void kernel_cgroup_cpu_changed_locked(void)
{
    for(struct kernel_cpu *cpu=scheduler.cpus;cpu;cpu=cpu->scheduler_next)
        kernel_cpu_request_schedule(cpu);
}

static struct kernel_cgroup *cpu_group(const struct kernel_task *task)
{
    struct kernel_cgroup *g=membership(task);
    while(g->parent && !__atomic_load_n(&g->cpu_inode,__ATOMIC_ACQUIRE))g=g->parent;
    return g;
}

static uint64_t cpu_refill(struct kernel_cgroup *g,uint64_t now)
{
    if(now>=g->cpu_start && now-g->cpu_start>=g->cpu_period) {
        g->cpu_start=now-(now%g->cpu_period);
        g->cpu_used=0;
    }
    return g->cpu_start+g->cpu_period;
}

static uint64_t cpu_entity_key(struct kernel_cgroup *g,unsigned cpu)
{
    uint64_t key=g->cpu_vruntime[cpu],min=g->parent->cpu_child_clock[cpu];
    return key<min?min:key;
}

void kernel_cgroup_cpu_charge(struct kernel_task *task,uint64_t ns)
{
    if(!ns || !fair_group_task(task) || !task->cgroup || !kernel_cgroup_cpu_active())return;
    unsigned cpu=kernel_cgroup_cpu_number(task->cpu);
    uint64_t now=0;
    for(struct kernel_cgroup *g=cpu_group(task);g->parent;g=g->parent) {
        uint64_t key=cpu_entity_key(g,cpu);
        uint32_t weight=__atomic_load_n(&g->cpu_weight,__ATOMIC_RELAXED);
        g->cpu_vruntime[cpu]=key+(ns*100)/weight;
        KERNEL_RAW_SCOPE(guard,&g->cpu_bandwidth);
        if(g->cpu_quota==UINT64_MAX)continue;
        if(!now)now=kernel_time_raw_ns();
        cpu_refill(g,now);
        uint64_t spent=now>=g->cpu_start?now-g->cpu_start:0;
        if(ns<spent)spent=ns;
        g->cpu_used+=spent;
    }
}

uint64_t kernel_cgroup_cpu_throttled(const struct kernel_task *task,uint64_t now)
{
    if(!fair_group_task(task) || !task->cgroup ||
       __atomic_load_n(&task->terminate_requested,__ATOMIC_RELAXED))return 0;
    uint64_t latest=0;
    for(struct kernel_cgroup *g=cpu_group(task);g->parent;g=g->parent) {
        KERNEL_RAW_SCOPE(guard,&g->cpu_bandwidth);
        if(g->cpu_quota==UINT64_MAX)continue;
        uint64_t end=cpu_refill(g,now);
        if(g->cpu_used>=g->cpu_quota && latest<end)latest=end;
    }
    return latest;
}

uint64_t kernel_cgroup_cpu_delay(const struct kernel_task *task,uint64_t now)
{
    if(!fair_group_task(task) || !task->cgroup)return 0;
    uint64_t delay=0;
    for(struct kernel_cgroup *g=cpu_group(task);g->parent;g=g->parent) {
        KERNEL_RAW_SCOPE(guard,&g->cpu_bandwidth);
        if(g->cpu_quota==UINT64_MAX)continue;
        uint64_t end=cpu_refill(g,now);
        uint64_t left=g->cpu_used<g->cpu_quota?g->cpu_quota-g->cpu_used:1;
#if BOAROS_MAX_CPUS > 1
        /* Bound the simultaneously executing siblings' unposted run time. */
        left/=BOAROS_MAX_CPUS;
        if(left<100000)left=100000;
        if(left>1000000)left=1000000;
#endif
        if(end-now<left)left=end-now;
        if(!delay || left<delay)delay=left;
    }
    return delay;
}

/* Compare siblings at the first fork in the hierarchy. Within one leaf the
 * ordinary picker keeps the nice-weighted task order. */
int kernel_cgroup_cpu_compare(const struct kernel_task *a,const struct kernel_task *b,unsigned cpu)
{
    struct kernel_cgroup *x=cpu_group(a),*y=cpu_group(b);
    if(x==y)return 0;
    struct kernel_cgroup *common=x,*other=y;
    while(common!=other) {
        common=common?common->parent:y;
        other=other?other->parent:x;
    }
    while(x!=common && x->parent!=common)x=x->parent;
    while(y!=common && y->parent!=common)y=y->parent;
    uint64_t one=x==common?a->ready_node.fair.key:cpu_entity_key(x,cpu);
    uint64_t two=y==common?b->ready_node.fair.key:cpu_entity_key(y,cpu);
    return one<two?-1:one>two?1:0;
}

void kernel_cgroup_cpu_pick(const struct kernel_task *task,unsigned cpu)
{
    if(!fair_group_task(task))return;
    struct kernel_cgroup *g=cpu_group(task);
    if(!g->parent) {
        if(g->cpu_child_clock[cpu]<task->ready_node.fair.key)
            g->cpu_child_clock[cpu]=task->ready_node.fair.key;
        return;
    }
    for(;g->parent;g=g->parent) {
        uint64_t key=cpu_entity_key(g,cpu);
        if(g->parent->cpu_child_clock[cpu]<key)g->parent->cpu_child_clock[cpu]=key;
    }
}

/* A domain hierarchy cannot split a thread group. The wait-domain transaction
 * also orders ordinary forks against migration, without adding a clone lock. */
int kernel_cgroup_move(struct kernel_cgroup *destination, int32_t tid, int thread,
    const struct kernel_credentials *credentials,const struct kernel_namespace *ns)
{
    struct kernel_cgroup *old = 0;
    unsigned released = 0;
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        KERNEL_RUN_SET(runs);
        if (!destination->linked) return -KERNEL_ENODEV;
        struct kernel_task *task = tid ? process_find_identity_in(tid,KERNEL_PID_TID,process_pid_active(kernel_task_current())) : kernel_task_current();
        if (!task || !task->accounted || task->retirement || !task->group_leader) return -KERNEL_ESRCH;
        if (!thread) task = task->group_leader;
        /* kernfs authorizes the selected leader even when only another
         * thread remains alive. Exiting tasks retain their original cgroup. */
        struct kernel_cgroup *source = membership(task);
        struct kernel_cgroup *shared=NULL;
        int error = kernel_cgroup_migration_permission(source,destination,credentials,ns,&shared);
        if (error) return error;
        if (thread && source != destination) return -KERNEL_EOPNOTSUPP;
        task = representative(task,thread);
        if (!task || membership(task) == destination) return 0;
        if (membership(task) != source) shared=NULL;
        error = kernel_cgroup_domain_locked(destination);
        if (error) return error;
        old = task->cgroup;
        struct kernel_task *leader = task->group_leader, *member = leader;
        unsigned moved = 0;
        do {
            if (live(member)) {
                if (member->cgroup != old) __builtin_trap();
                if(kernel_cgroup_cpu_active() && member->wait.on_cpu && member->cpu)
                    scheduler_fair_account(member,scheduler_cpu_execution_ns(member->cpu,member));
                if (old) { if (!old->members) __builtin_trap(); old->members--; released++; }
                member->cgroup = destination->parent ? kernel_cgroup_get(destination) : NULL;
                if (member->cgroup) member->cgroup->members++;
                moved++;
            }
            member = member->group_next;
        } while (member != leader);
        kernel_cgroup_pids_move_locked(old,destination,shared,moved);
    }
    while (released--) kernel_cgroup_put(old);
    return 0;
}

/* A process whose leader has exited is represented by its first live
 * member. Visit each group once, not once for every thread or printed PID. */
static struct kernel_task *representative(struct kernel_task *task, int threads)
{
    if (threads) return live(task) ? task : 0;
    if (!task->accounted || task->retirement || task->group_leader != task) return 0;
    struct kernel_task *member = task;
    do {
        if (live(member)) return member;
        member = member->group_next;
    } while (member != task);
    return 0;
}

unsigned kernel_cgroup_swap_reserve(struct kernel_cgroup *owner,unsigned count)
{
    KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
    for(struct kernel_cgroup *g=owner;g->parent;g=g->parent) {
        if(!g->memory_inode)continue;
        uint64_t used=__atomic_load_n(&g->swap_pages,__ATOMIC_RELAXED);
        if(used>=g->swap_limit)return 0;
        if(count>g->swap_limit-used)count=g->swap_limit-used;
    }
    for(struct kernel_cgroup *g=owner;g->parent;g=g->parent)
        __atomic_fetch_add(&g->swap_pages,count,__ATOMIC_RELAXED);
    if(owner->parent && __atomic_fetch_add(&owner->refs,count,__ATOMIC_RELAXED)>UINT32_MAX-count)
        __builtin_trap();
    return count;
}

void kernel_cgroup_swap_release(struct kernel_cgroup *owner)
{
    for(struct kernel_cgroup *g=owner;g->parent;g=g->parent)
        __atomic_fetch_sub(&g->swap_pages,1,__ATOMIC_RELAXED);
    kernel_cgroup_memory_release(owner,0,CG_MEM_ANON);
}

int kernel_cgroup_swap_restore(struct kernel_cgroup *owner,struct physical_page_allocator *a,uint64_t page,unsigned window,int shared)
{
    /* An ordinary fault retries after dropping the MM writer. Only the
     * outer pressure path may reclaim or block on another address space. */
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        while(owner->parent && (!owner->linked || !owner->memory_inode))owner=owner->parent;
        if(!owner->parent)return 0;
        struct kernel_cgroup *limit=reserve_memory_locked(owner,1,1,shared?CG_MEM_SHMEM:CG_MEM_ANON);
        if(limit) {
            if(!window)return -KERNEL_ENOMEM;
            struct kernel_task *current=kernel_task_current();
            kernel_cgroup_memory_event(limit,CG_EVENT_MAX);
            if(!current->arch.user_mode || !kernel_cgroup_memory_contains(limit,current->cgroup))
                return -KERNEL_EBUSY;
            current->oom_denied=window;
            return -KERNEL_ENOMEM;
        }
    }
    physical_page_set_cgroup_owner(a,page,owner,shared?CG_MEM_SHMEM:CG_MEM_ANON);
    return 0;
}

/* Borrow only the record page across the scheduler lock boundary. A
 * concurrent exit can release the MM, so the scanner rechecks it under
 * the operation writer before touching any address-space resources. */
static struct kernel_task *next_memory_task(struct kernel_task *cursor,
    struct kernel_mm_record *exclude,struct kernel_mm_pagemap *view)
{
    struct kernel_task *next;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        next=cursor?cursor->all_next:scheduler.all_tasks;
        if(next)scheduler_task_get_locked(next);
        if(cursor) {
            struct kernel_task *t=representative(cursor,0);
            if(t && t->mm.record!=exclude && !t->group_leader->group_exiting && t->mm.state==KERNEL_MM_LIVE)
                kernel_mm_pagemap_hold(&t->mm,view);
        }
    }
    if(cursor)scheduler_task_put(cursor);
    return next;
}

void kernel_memory_compact(struct physical_page_allocator *allocator)
{
    struct physical_page_compaction scan;
    physical_page_compaction_begin(allocator,&scan,ARCH_MMU_HUGE_ORDER);
    SCHEDULER_TASK_BORROW(cursor,next_memory_task(NULL,NULL,NULL));
    while(cursor) {
        struct kernel_mm_pagemap view={0};
        cursor=next_memory_task(cursor,NULL,&view);
        if(!view.record)continue;
        if(view.allocator==allocator)kernel_mm_compact_private(&view,&scan);
        kernel_mm_pagemap_put(&view);
    }
}

static uint64_t swap_scan_tasks(struct kernel_cgroup *scope,uint64_t target,int fallback,uint64_t fault_frame)
{
    struct kernel_memory_scan scan={.root=scope,.target=target,.fallback=fallback,
        .fault_frame=fault_frame,.type=CG_MEM_ANON};
    if(!kernel_swap_active() || !kernel_scheduler_can_sleep() ||
       kernel_io_context_current()->user_pins)return 0;
    struct kernel_lock_guard *held=kernel_io_context_current()->locks;
    if(held && held->lock->rank>=25)return 0;
    uint64_t freed=0;
    struct kernel_task *current=kernel_task_current();
    struct kernel_mm_pagemap local={0};
    SCHEDULER_TASK_BORROW(cursor,NULL);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        if(!kernel_swap_cached_bytes())
            for(struct kernel_cgroup *g=scope;g && g->parent;g=g->parent)
                if(g->memory_inode && __atomic_load_n(&g->swap_pages,__ATOMIC_RELAXED)>=g->swap_limit)
                    return 0;
        if(current->arch.user_mode && current->mm.state==KERNEL_MM_LIVE)
            kernel_mm_pagemap_hold(&current->mm,&local);
    }
    if(local.record) {
        freed=kernel_swap_scan(&local,&scan,target);
        kernel_mm_pagemap_put(&local);
        if(freed>=target)return freed;
    }
    cursor=next_memory_task(NULL,NULL,NULL);
    while(cursor && freed<target) {
        struct kernel_mm_pagemap view={0};
        cursor=next_memory_task(cursor,current->mm.record,&view);
        if(view.record) {
            freed+=kernel_swap_scan(&view,&scan,target-freed);
            kernel_mm_pagemap_put(&view);
        }
    }
    return freed;
}

static uint64_t swap_reclaim(struct kernel_cgroup *scope,uint64_t target,uint64_t fault_frame)
{
    if(!scope && kernel_swap_cached_bytes()) {
        uint64_t freed=kernel_swap_cache_reclaim(NULL,target);
        if(freed)return freed;
    }
    uint64_t freed=swap_scan_tasks(scope,target,0,fault_frame);
    if(!freed && scope && kernel_swap_cached_bytes())freed=kernel_swap_cache_reclaim(scope,target);
    return freed?freed:swap_scan_tasks(scope,target,1,fault_frame);
}

uint64_t kernel_swap_reclaim(struct kernel_cgroup *scope,uint64_t target)
{
    return swap_reclaim(scope,target,0);
}

/* Linux retries a stalled high reclaim up to MAX_RECLAIM_RETRIES.
 * A charging thread requests its own batch first, then SWAP_CLUSTER_MAX
 * pages at a time. A threshold writer targets the current excess. */
enum { HIGH_RETRIES=16, HIGH_RETRY_PAGES=32, HIGH_BACKGROUND_PAGES=64 };

static uint64_t reclaim_high(struct kernel_cgroup *scope,uint64_t fault_frame,
    uint64_t target,bool writer)
{
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        uint64_t used=cgroup_resident_pages(scope);
        if (!scope->linked || !scope->memory_inode || used<=scope->memory_high) return 0;
        if (writer) target=used-scope->memory_high;
        else kernel_cgroup_memory_event(scope,CG_EVENT_HIGH);
    }
    /* Recheck every round. A busy writeback is still charged as cache,
     * whereas a swapless anonymous workload has no cache to walk. */
    uint64_t freed=0;
    if (__atomic_load_n(&scope->memory_pages[CG_MEM_CACHE],__ATOMIC_RELAXED))
        freed=kernel_page_cache_reclaim_group(scope->heap->page_allocator,scope,target);
    if (!freed && kernel_swap_active()) freed=swap_reclaim(scope,target,fault_frame);
    return freed;
}

void kernel_cgroup_enforce_high(struct kernel_cgroup *scope)
{
    struct kernel_task *task=kernel_task_current();
    unsigned retries=HIGH_RETRIES;
    while (!task->terminate_requested && !kernel_signal_has_pending(task)) {
        if (reclaim_high(scope,0,0,true)) continue;
        if (!retries || (!kernel_cgroup_has_dirty(scope) && !kernel_swap_active())) break;
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            if (!scope->linked || !scope->memory_inode ||
                cgroup_resident_pages(scope)<=scope->memory_high) break;
        }
        --retries;
    }
}

void kernel_cgroup_high_readahead(struct kernel_cgroup *owner)
{
    struct kernel_task *task=kernel_task_current();
    if(!task->memory_high_pages)return;
    task->memory_high_pages=0;
    if (task->terminate_requested) return;
    for(struct kernel_cgroup *g=owner;g->parent;g=g->parent)
        reclaim_high(g,0,HIGH_BACKGROUND_PAGES,false);
}

/* Use the same 20 fractional bits as memcontrol.c. The 64-page charge
 * unit cancels the scale factor. Clamp before multiplying by the charge. */
static uint64_t high_delay(struct kernel_cgroup *owner,uint32_t pages)
{
    uint64_t ratio=0;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        for(struct kernel_cgroup *g=owner;g->parent;g=g->parent) {
            uint64_t used=cgroup_resident_pages(g),high=g->memory_high?:1;
            if(!g->linked || !g->memory_inode || used<=high)continue;
            uint64_t over=((used-high)<<20)/high;
            if(over>ratio)ratio=over;
        }
    }
    if (!ratio || !pages) return 0;
    if (ratio>=(2U<<20)) return 2000;
    uint64_t square=ratio*ratio;
    if (square>(UINT64_C(2)<<40)/pages) return 2000;
    return (square*pages*1000)>>40;
}

void kernel_cgroup_high_return(struct kernel_task *task,uint64_t fault)
{
    uint32_t pages=task->memory_high_pages;
    task->memory_high_pages=0;
#if BOAROS_USER_SMP
    __atomic_fetch_and(&task->user_return_pending,~KERNEL_USER_RETURN_MEMORY_HIGH,__ATOMIC_ACQ_REL);
#endif
    if(task->terminate_requested)return;
    struct kernel_cgroup *owner=kernel_cgroup_memory_owner();
    if(!owner)return;
    uint64_t frame=0;
    struct kernel_mm_mapping mapping;
    if(fault && kernel_swap_active() && !kernel_mm_lookup(&task->mm,fault,&mapping))
        frame=mapping.physical_address&~BOAROS_PAGE_MASK;
    uint64_t delay=0,target=pages;
    unsigned retries=HIGH_RETRIES;
    while (!task->terminate_requested) {
        uint64_t reclaimed=0;
        for (struct kernel_cgroup *g=owner;g->parent;g=g->parent)
            reclaimed+=reclaim_high(g,frame,target,false);
        delay=high_delay(owner,pages);
        if (delay<=10) break;
        if (!reclaimed) {
            if (!retries) break;
            --retries;
        }
        target=HIGH_RETRY_PAGES;
    }
    kernel_cgroup_put(owner);
    if(delay<=10 || task->terminate_requested)return;
    uint64_t deadline;
    enum kernel_wait_wake_reason reason;
    if(!kernel_time_deadline_from_monotonic(kernel_time_monotonic_ns()+delay*1000000,&deadline) &&
       kernel_scheduler_block_current(NULL,deadline,KERNEL_WAIT_KILLABLE,&reason))__builtin_trap();
}

/* Wait for MM release, not waitpid(): a parent may be the allocating task
 * and cannot reap its child while blocked inside the fault. */
static struct kernel_wait_queue oom_progress=KERNEL_WAIT_QUEUE_STATIC_INITIALIZER;
static uint64_t oom_generation;

void kernel_cgroup_oom_done(struct kernel_task *task)
{
    KERNEL_IRQ_SCOPE(irq);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        task->oom_reaping=0;
        __atomic_fetch_add(&oom_generation,1,__ATOMIC_RELEASE);
    }
    if(kernel_wait_queue_wake_all(&oom_progress))__builtin_trap();
}

static struct kernel_task *oom_member(struct kernel_task *leader,struct kernel_cgroup *scope)
{
    if(leader!=leader->group_leader || leader==scheduler.init_task ||
       leader->group_exiting || leader->group_execing)return NULL;
    struct kernel_task *t=representative(leader,0);
    if(!t || !t->limits || t->limits->oom_score_adj==-1000 || t->vfork_child ||
       t->terminate_requested || t->mm.state!=KERNEL_MM_LIVE ||
       !kernel_cgroup_memory_contains(scope,t->cgroup))return NULL;
    return t;
}

static int oom_select_locked(struct kernel_cgroup *scope,uint64_t limit)
{
    struct kernel_task *victim=NULL;
    int64_t highest=INT64_MIN;
    for(struct kernel_task *p=scheduler.all_tasks;p;p=p->all_next) {
        if(p->oom_reaping && kernel_cgroup_memory_contains(scope,p->cgroup))return 1;
        struct kernel_task *t=oom_member(p,scope);
        if(!t)continue;
        int64_t score=(int64_t)kernel_mm_oom_pages(&t->mm)+
            (int64_t)t->limits->oom_score_adj*(int64_t)(limit/1000);
        if(score>highest) { highest=score;victim=t; }
    }
    kernel_cgroup_memory_event(scope,CG_EVENT_OOM);
    if(!victim)return 0;
    struct kernel_cgroup *unit=NULL;
    for(struct kernel_cgroup *g=victim->cgroup;g;g=g->parent) {
        if(g->oom_group)unit=g;
        if(g==scope)break;
    }
    if(unit)kernel_cgroup_memory_event(unit,CG_EVENT_GROUP_KILL);
    for(struct kernel_task *p=scheduler.all_tasks;p;p=p->all_next) {
        struct kernel_task *t=oom_member(p,scope);
        if(!t)continue;
        if(t->mm.record!=victim->mm.record &&
           (!unit || !kernel_cgroup_memory_contains(unit,t->cgroup)))continue;
        kernel_cgroup_memory_event(t->cgroup,CG_EVENT_KILL);
        process_oom_kill_locked(p);
    }
    return 1;
}

static int over_limit(struct kernel_cgroup *g,uint64_t used,uint64_t max,int fault)
{
    return g->linked && g->memory_inode && (fault?used>=max:used>max);
}

/* Re-read the limit after each blocking operation. Another writer may
 * relax memory.max while the previous writer is waiting for writeback. */
static int relieve(struct kernel_cgroup *scope,int fault)
{
    struct kernel_task *current=kernel_task_current();
    for(;;) {
        uint64_t needed;
        if(current->terminate_requested)return 0;
        if(!fault && kernel_signal_has_pending(current))return 0;
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            uint64_t used=cgroup_resident_pages(scope),max=scope->memory_limit;
            if(!over_limit(scope,used,max,fault) ||
               (fault && !kernel_cgroup_memory_contains(scope,current->cgroup)))return 1;
            needed=used-max+fault;
        }
        if(kernel_page_cache_reclaim_group(scope->heap->page_allocator,scope,needed))continue;
        if(kernel_swap_active()) {
            /* Only a sequential swap fault requests headroom for the next
             * cluster. One successful page still suffices for retry. */
            if(fault && current->oom_denied>needed)needed=current->oom_denied;
            if(kernel_swap_reclaim(scope,needed))continue;
        }
        KERNEL_IRQ_SCOPE(irq);
        uint64_t generation,deadline=0;
        int pending;
        {
            KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
            uint64_t used=cgroup_resident_pages(scope),max=scope->memory_limit;
            if(!over_limit(scope,used,max,fault) ||
               (fault && !kernel_cgroup_memory_contains(scope,current->cgroup)))return 1;
            if(current->terminate_requested)return 0;
            generation=__atomic_load_n(&oom_generation,__ATOMIC_RELAXED);
            pending=oom_select_locked(scope,max);
            if(current->terminate_requested || (!pending && !fault))return 0;
        }
        /* A fault in an exempt task cannot be resolved by killing that
         * task. Back off for a tick while waiting for a limit or usage change. */
        if(!pending && kernel_time_deadline_from_monotonic(
               kernel_time_monotonic_ns()+UINT64_C(1000000000)/KERNEL_TICKS_PER_SECOND,&deadline))return 1;
        enum kernel_wait_wake_reason reason;
        if(KERNEL_WAIT_RECHECK(&oom_progress,deadline,fault?KERNEL_WAIT_KILLABLE:KERNEL_WAIT_INTERRUPTIBLE,
                &reason,__atomic_load_n(&oom_generation,__ATOMIC_ACQUIRE)==generation))
            __builtin_trap();
        if(reason==KERNEL_WAIT_SIGNALLED)return 0;
    }
}

void kernel_cgroup_enforce_max(struct kernel_cgroup *scope)
{
    (void)relieve(scope,0);
}

int kernel_cgroup_fault_pressure(struct kernel_task *task)
{
    struct kernel_cgroup *scope;
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        for(scope=memory_group(task);scope && scope->parent;scope=scope->parent) {
            if(scope->memory_inode && cgroup_resident_pages(scope)>=scope->memory_limit)break;
        }
        if(!scope || !scope->parent)return 1;
        kernel_cgroup_get(scope);
    }
    int retry=relieve(scope,1);
    kernel_cgroup_put(scope);
    return retry;
}

#include <string.h>
int kernel_cgroup_members_snapshot(struct kernel_cgroup *group, int threads,
    struct kernel_heap *heap, char **buffer, size_t *length)
{
    /* The executing reader retains its active view across heap preparation. */
    struct kernel_pid_registry *view=process_pid_active(kernel_task_current());
    const int nonroot=group->parent!=NULL;
    const int count_threads=nonroot&&threads;
    size_t capacity = 0;
    for (;;) {
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            if (!group->linked) return -KERNEL_ENODEV;
            /* Nonroot membership counts live threads, including those with
             * PID 0 in this reader's view. Root membership is implicit. */
            if (count_threads) {
                if (capacity<group->members) capacity=group->members;
            } else if (!nonroot || group->members) {
                for (struct kernel_task *task=scheduler.all_tasks;task;task=task->all_next) {
                    struct kernel_task *member=representative(task,threads);
                    if (member && membership(member)==group) capacity++;
                }
            }
        }
        if (capacity > (SIZE_MAX-1)/12) return -KERNEL_ENOMEM;
        char *data=0;
        if (kernel_heap_allocate(heap,capacity*12+1,(void **)&data)) return -KERNEL_ENOMEM;
        size_t rows=0;int error=0;
        {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            const size_t limit=count_threads?group->members:SIZE_MAX;
            /* Allocation can race with a fork, exit, or whole-group move. */
            if (!group->linked) error=-KERNEL_ENODEV;
            else if (count_threads && limit>capacity) error=-KERNEL_EAGAIN;
            else if (!nonroot || group->members) for (struct kernel_task *task=scheduler.all_tasks;task;task=task->all_next) {
                struct kernel_task *member=representative(task,threads);
                if (!member || membership(member)!=group) continue;
                if (rows==capacity) {error=-KERNEL_EAGAIN;break;}
                /* Translate under the identity lock and format after releasing it. */
                uint32_t pid=(uint32_t)kernel_pid_number_in(process_identity(member,
                    threads?KERNEL_PID_TID:KERNEL_PID_TGID),view);
                memcpy(data+rows*12,&pid,sizeof(pid));
                if (++rows==limit) break;
            }
        }
        if (!error) {
            size_t used=0;
            /* Each decimal row is at most eleven bytes, so forward
             * formatting cannot overwrite an unread twelve-byte slot. */
            for (size_t row=0;row<rows;row++) {
                uint32_t pid;
                memcpy(&pid,data+row*12,sizeof(pid));
                char digits[10];size_t n=0;
                do {digits[n++]=(char)('0'+pid%10);pid/=10;} while(pid);
                while(n)data[used++]=digits[--n];
                data[used++]='\n';
            }
            data[used]=0;*buffer=data;*length=used;return 0;
        }
        kernel_heap_release(heap,data);
        if (error!=-KERNEL_EAGAIN) return error;
        /* Geometric slack bounds retries under a concurrent fork burst. */
        if (capacity>SIZE_MAX/2) return -KERNEL_ENOMEM;
        capacity=capacity*2+1;
    }
}

int kernel_cgroup_populated(struct kernel_cgroup *group)
{
    KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
    for (struct kernel_task *task = scheduler.all_tasks; task; task = task->all_next) {
        if (!live(task)) continue;
        for (struct kernel_cgroup *ancestor = membership(task); ancestor; ancestor = ancestor->parent)
            if (ancestor == group) return 1;
    }
    return 0;
}

int kernel_proc_cgroup(int32_t pid, uint64_t identity, int thread,
    struct kernel_heap *heap, char **buffer, size_t *length)
{
    char *data = 0;
    if (kernel_heap_allocate(heap,4102,(void **)&data)) return -KERNEL_ENOMEM;
    size_t begin = 4100;
    data[4100] = '\n'; data[4101] = 0;
    int error = 0;
    struct kernel_cgroup *root=kernel_cgroup_namespace_root(kernel_cgroup_namespace_current());
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        struct kernel_task *task = process_find_identity(pid,thread ? KERNEL_PID_TID : KERNEL_PID_TGID);
        if (!task || !task->accounted || task->retirement || (thread ? process_identity(task,KERNEL_PID_TID)->generation : process_identity_generation(task)) != identity)
            error = -KERNEL_ESRCH;
        else {
            struct kernel_cgroup *group = membership(task);
            if (!group->linked) {begin-=10;memcpy(data+begin," (deleted)",10);}
            struct kernel_cgroup *common=root;
            if (root->parent) {
                common=group;
                struct kernel_cgroup *ancestor=root;
                while(common!=ancestor) {
                    common=common?common->parent:root;
                    ancestor=ancestor?ancestor->parent:group;
                }
            }
            for (; group!=common; group=group->parent) {
                size_t count = strlen(group->name);
                if (begin < count + 4) { error = -KERNEL_ENAMETOOLONG; break; }
                begin -= count; memcpy(data+begin,group->name,count); data[--begin] = '/';
            }
            for (; root!=common && !error; root=root->parent) {
                if(begin<6){error=-KERNEL_ENAMETOOLONG;break;}
                begin-=3;memcpy(data+begin,"/..",3);
            }
            if(begin==4100 || data[begin]!='/')data[--begin]='/';
        }
    }
    if (error) { kernel_heap_release(heap,data); return error; }
    begin -= 3; memcpy(data+begin,"0::",3);
    *length = 4101-begin;
    memmove(data,data+begin,*length+1);
    *buffer = data;
    return 0;
}
