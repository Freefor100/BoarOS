#define _GNU_SOURCE
#include "../../kernel/bpf/private.h"
#include <kernel/accounting.h>
#include <kernel/credentials.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/task.h>
#include <kernel/trace_events.h>
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* Hosted dependencies model FD/task ownership and an explicitly blocked VM
 * invocation. The production trace registration, targeting, ioctl, links,
 * user ABI and object information code is linked without replacement. */
struct kernel_task {int tid,borrows;uint64_t scheduled_ns;};
static struct kernel_task actor={.tid=142},other={.tid=143},replacement={.tid=144};
static struct kernel_task *local_other=&other;
static struct kernel_heap heap;
static struct kernel_files files={.heap=&heap};
static struct bpf_object *fds[128];
static uint32_t next_id=1;
static unsigned allocations,invocations,privileged=1;
static int filter_result=1;
static _Thread_local struct kernel_cpu cpu={.initialized=KERNEL_CPU_INITIALIZED};
static _Thread_local unsigned locks,acquisitions,tid_reads;
static pthread_mutex_t mutex=PTHREAD_MUTEX_INITIALIZER;
static pthread_barrier_t admitted,resume;
static int pause_vm;
static int reenter_vm;
static uint64_t program_order[9];
static unsigned ordered_calls,snapshot_acquisitions;
static int record_order;
void *sync_test_cpu(void){return &cpu;}
void kernel_preempt_disable(void){cpu.preempt_depth++;}
void kernel_preempt_enable(void){assert(cpu.preempt_depth);cpu.preempt_depth--;}
unsigned kernel_cpu_get_boot_count(void){return 2;}
uint64_t kernel_time_raw_ns(void){return 0;}
void kernel_rwlock_init(struct kernel_rwlock *lock,uint32_t rank,uintptr_t key)
{(void)lock;(void)rank;(void)key;}
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *h,size_t n,void **out)
{return kernel_heap_allocate_zeroed(h,1,n,out);}
void bpf_perf_ring_destroy(struct bpf_perf *event){assert(!event->ring);}
void kernel_raw_lock_init(struct kernel_raw_lock *l,uint32_t rank)
{l->rank=rank;l->initialized=KERNEL_RAW_INITIALIZED;}
void kernel_raw_lock_acquire(struct kernel_raw_lock *l,struct kernel_raw_guard *g)
{assert(!locks);pthread_mutex_lock(&mutex);locks++;acquisitions++;g->lock=l;}
void kernel_raw_lock_release(struct kernel_raw_guard *g)
{assert(locks==1);locks--;g->lock=NULL;pthread_mutex_unlock(&mutex);}
static void barrier(pthread_barrier_t *b){int r=pthread_barrier_wait(b);assert(!r || r==PTHREAD_BARRIER_SERIAL_THREAD);}
static const struct kernel_credentials creds;
const struct kernel_credentials *kernel_credentials_current(void){return &creds;}
int kernel_credentials_capable(const struct kernel_credentials *c,unsigned cap){(void)c;(void)cap;return privileged;}
enum kernel_task_status kernel_task_mm_borrow_mutable(struct kernel_task *t,struct kernel_mm **mm)
{assert(t==&actor);*mm=NULL;return 0;}
enum kernel_task_status kernel_task_files_borrow(struct kernel_task *t,struct kernel_files **f)
{assert(t==&actor);*f=&files;return 0;}
enum kernel_task_status kernel_task_user_tid(const struct kernel_task *t,kernel_pid_t *id){*id=t->tid-100;return 0;}
enum kernel_task_status kernel_task_tid(const struct kernel_task *t,kernel_pid_t *id)
{tid_reads++;*id=t->tid;return 0;}
struct kernel_task *kernel_task_find_user_tid(struct kernel_task *caller,kernel_pid_t id)
{assert(caller==&actor);struct kernel_task *t=id==42?&actor:id==43?local_other:NULL;if(t)t->borrows++;return t;}
/* Retain the root boundary for the parent-source counterexample. */
struct kernel_task *kernel_task_find_by_tid(kernel_pid_t id)
{struct kernel_task *t=id==142?&actor:id==143?&other:NULL;if(t)t->borrows++;return t;}
int kernel_task_has_user_context(const struct kernel_task *t){return !!t;}
void kernel_task_lookup_put(struct kernel_task *t){assert(t->borrows>0);t->borrows--;}
int kernel_task_perf_clock_authorize(const struct kernel_task *caller,const struct kernel_task *target,int perfmon)
{return caller==target || perfmon?0:-KERNEL_EACCES;}
uint64_t kernel_task_scheduled_ns(const struct kernel_task *t){assert(t->borrows);return t->scheduled_ns;}
int bpf_user_copy(struct kernel_mm *mm,uint64_t a,void *p,size_t n,int from)
{(void)mm;assert(!locks);if(n && a<4096)return -KERNEL_EFAULT;if(from)memcpy(p,(void *)(uintptr_t)a,n);else memcpy((void *)(uintptr_t)a,p,n);return 0;}
enum kernel_heap_status kernel_heap_allocate_zeroed(struct kernel_heap *h,size_t n,size_t s,void **p)
{(void)h;assert(!locks);*p=calloc(n,s);if(!*p)return KERNEL_HEAP_STATUS_EMPTY;allocations++;return 0;}
void kernel_heap_release(struct kernel_heap *h,void *p){(void)h;assert(!locks&&allocations);allocations--;free(p);}
void bpf_object_initialize(struct bpf_object *o,struct kernel_heap *h,unsigned k){o->kind=k;o->heap=h;o->references=1;}
int bpf_object_publish(struct bpf_object *o){o->id=__atomic_fetch_add(&next_id,1,__ATOMIC_RELAXED);return 0;}
void bpf_object_get(struct bpf_object *o){assert(__atomic_fetch_add(&o->references,1,__ATOMIC_RELAXED)>0);}
void bpf_object_put(struct bpf_object *o)
{
    if(!o)return;
    assert(!locks);unsigned n=__atomic_fetch_sub(&o->references,1,__ATOMIC_ACQ_REL);assert(n);
    if(n!=1)return;
    if(o->kind==BPF_OBJECT_PERF)bpf_perf_destroy((void *)o);
    else if(o->kind==BPF_OBJECT_LINK){struct bpf_link *l=(void *)o;bpf_link_detach(l);kernel_bpf_program_put(l->program);bpf_object_put(&l->event->object);}
    kernel_heap_release(&heap,o);
}
void kernel_bpf_program_get(struct kernel_bpf_program *p){bpf_object_get(&p->object);}
void kernel_bpf_program_put(struct kernel_bpf_program *p){if(p)bpf_object_put(&p->object);}
struct bpf_object *bpf_object_fd(struct kernel_files *f,int32_t fd,unsigned kind,int *error)
{(void)f;*error=fd<0 || fd>=128 || !fds[fd]?-KERNEL_EBADF:fds[fd]->kind!=kind?-KERNEL_EINVAL:0;if(*error)return NULL;bpf_object_get(fds[fd]);return fds[fd];}
int kernel_bpf_program_fd(struct kernel_files *f,int32_t fd,uint32_t type,struct kernel_bpf_program **out)
{int e;struct bpf_object *o=bpf_object_fd(f,fd,BPF_OBJECT_PROGRAM,&e);if(!o)return e;*out=(void *)o;if((*out)->type!=type){bpf_object_put(o);return -KERNEL_EINVAL;}return 0;}
int bpf_object_install(struct kernel_files *f,struct bpf_object *o,uint32_t mode,uint32_t flags)
{(void)f;assert(mode==2 && flags<=1);for(int i=3;i<128;i++)if(!fds[i]){bpf_object_get(o);fds[i]=o;return i;}return -KERNEL_EMFILE;}
static void close_fd(int fd)
{struct bpf_object *o=fds[fd];assert(o);fds[fd]=NULL;if(o->kind==BPF_OBJECT_PERF)bpf_perf_close_file((void *)o);bpf_object_put(o);}
int bpf_program_trace_context(struct kernel_bpf_program *p,uint32_t type)
{assert(!locks);return p->type==BPF_TRACEPOINT && type<=2?0:-KERNEL_EINVAL;}
uint64_t bpf_runtime_run(struct kernel_bpf_program *p,struct kernel_task *t,void *ctx,uint32_t size,const struct kernel_bpf_packet *packet,uint64_t cookie)
{
    if(record_order){
        assert(ordered_calls<sizeof(program_order)/sizeof(program_order[0]));
        program_order[ordered_calls++]=cookie;
    }else assert(!cookie || cookie==987);
    assert(!locks && !packet && t);
    assert(__atomic_load_n(&p->object.references,__ATOMIC_RELAXED));
    struct kernel_trace_sys_enter *e=ctx;assert(e->common.pid==t->tid && e->id==155);
    assert(size==sizeof(*e) && e->args[0]==123 && e->args[5]==456);
    __atomic_fetch_add(&invocations,1,__ATOMIC_RELAXED);
    if(reenter_vm){
        reenter_vm=0;
        kernel_bpf_trace_enter(t,e->id,e->args);
    }
    if(__atomic_load_n(&pause_vm,__ATOMIC_ACQUIRE)){barrier(&admitted);barrier(&resume);}
    return filter_result;
}
struct perf_attr {uint32_t type,size;uint64_t config,period,sample,read_format,flags;uint32_t wakeup,bp;uint64_t rest[11];};
static int open_event(int pid,int cpu_id)
{struct perf_attr a={.type=2,.size=sizeof(a),.config=1,.flags=1};return kernel_bpf_perf_open(&actor,(uintptr_t)&a,pid,cpu_id,-1,8);}
static void emit(struct kernel_task *t)
{uint64_t args[6]={123,0,0,0,0,456};kernel_bpf_trace_enter(t,155,args);}
static void *running(void *unused)
{
    (void)unused;
    emit(&actor);
    if(record_order)snapshot_acquisitions=acquisitions;
    return NULL;
}
static int new_program(void)
{
    struct kernel_bpf_program *p;assert(!kernel_heap_allocate_zeroed(&heap,1,sizeof(*p),(void **)&p));
    bpf_object_initialize(&p->object,&heap,BPF_OBJECT_PROGRAM);p->type=BPF_TRACEPOINT;bpf_object_publish(&p->object);
    int fd=bpf_object_install(&files,&p->object,2,1);bpf_object_put(&p->object);return fd;
}
static void io(int fd,uint64_t command,uint64_t arg){assert(!bpf_perf_ioctl((void *)fds[fd],&actor,&files,command,arg));}
static uint64_t count(int fd)
{uint64_t value=0;size_t n=0;assert(!bpf_perf_read((void *)fds[fd],&value,8,&n)&&n==8);return value;}
static void counter_only(void)
{
    int fd=open_event(0,0);
    assert(fd>=0);
    io(fd,0x2400,0);
    unsigned before=acquisitions,tids=tid_reads,calls=invocations;
    emit(&actor);
    assert(acquisitions==before+1 && tid_reads==tids && invocations==calls);
    assert(count(fd)==1);
    emit(&other);
    cpu.logical_id=1;
    emit(&actor);
    cpu.logical_id=0;
    assert(count(fd)==1);
    io(fd,0x2403,0);
    io(fd,0x2401,0);
    emit(&actor);
    assert(!count(fd));
    close_fd(fd);
    assert(!actor.borrows && !allocations);
}

static void snapshot_close(void)
{
    int prog=new_program(),last_prog=new_program(),events[9],links[9];
    for(unsigned i=0;i<9;i++){
        events[i]=open_event(0,-1);
        assert(events[i]>=0);
        io(events[i],0x2400,0);
    }
    /* Register in forward order and attach backwards. */
    for(unsigned i=9;i-->0;){
        union bpf_attribute attr={.link={.program_fd=i==8?last_prog:prog,.target_fd=events[i],
            .attach_type=41,.cookie=i+1}};
        links[i]=bpf_link_create(&files,&attr);
        assert(links[i]>=0);
    }
    assert(!pthread_barrier_init(&admitted,NULL,2));
    assert(!pthread_barrier_init(&resume,NULL,2));
    ordered_calls=0;
    record_order=1;
    pause_vm=1;
    pthread_t thread;
    assert(!pthread_create(&thread,NULL,running,NULL));
    barrier(&admitted);
    /* The ninth program belongs to the already acquired snapshot. The
     * replacement and its counter belong to subsequent events. */
    close_fd(links[8]);
    close_fd(events[8]);
    close_fd(last_prog);
    assert(actor.borrows==8);
    int replacement_fd=open_event(0,-1);
    assert(replacement_fd>=0);
    io(replacement_fd,0x40042408,prog);
    io(replacement_fd,0x2400,0);
    io(events[0],0x2401,0);
    __atomic_store_n(&pause_vm,0,__ATOMIC_RELEASE);
    barrier(&resume);
    assert(!pthread_join(thread,NULL));
    /* One acquisition selects every program. The other commits counts. */
    assert(ordered_calls==9 && snapshot_acquisitions==2);
    for(unsigned i=0;i<9;i++)assert(program_order[i]==i+1);
    assert(!count(events[0]) && count(events[1])==1 && !count(replacement_fd));
    assert(actor.borrows==9);
    record_order=0;
    for(unsigned i=0;i<8;i++){
        close_fd(links[i]);
        close_fd(events[i]);
    }
    close_fd(replacement_fd);
    close_fd(prog);
    pthread_barrier_destroy(&admitted);
    pthread_barrier_destroy(&resume);
    assert(!actor.borrows && !allocations);
}

static void lifecycle(void)
{
    int prog=new_program(),fd=open_event(0,-1);assert(fd>=0 && actor.borrows==1);
    io(fd,0x40042408,prog);emit(&actor);assert(invocations==1 && count(fd)==0);
    io(fd,0x2400,0);emit(&actor);assert(invocations==2 && count(fd)==1);
    emit(&other);assert(invocations==3 && count(fd)==1);
    cpu.logical_id=1;emit(&actor);assert(invocations==4 && count(fd)==2);cpu.logical_id=0;
    io(fd,0x2401,0);emit(&actor);assert(invocations==5 && count(fd)==2);io(fd,0x2400,0);
    assert(!pthread_barrier_init(&admitted,NULL,2));assert(!pthread_barrier_init(&resume,NULL,2));
    pause_vm=1;pthread_t thread;assert(!pthread_create(&thread,NULL,running,NULL));barrier(&admitted);
    close_fd(fd);assert(!actor.borrows);assert(invocations==6);
    __atomic_store_n(&pause_vm,0,__ATOMIC_RELEASE);emit(&actor);assert(invocations==6);
    barrier(&resume);assert(!pthread_join(thread,NULL));
    assert(!actor.borrows);pthread_barrier_destroy(&admitted);pthread_barrier_destroy(&resume);
    fd=open_event(-1,1);io(fd,0x40042408,prog);io(fd,0x2400,0);emit(&actor);assert(invocations==7 && count(fd)==0);
    cpu.logical_id=1;emit(&other);assert(invocations==8 && count(fd)==1);cpu.logical_id=0;close_fd(fd);
    fd=open_event(0,-1);union bpf_attribute a={.link={.program_fd=prog,.target_fd=fd,.attach_type=41,.cookie=987}};
    int link=bpf_link_create(&files,&a);assert(link>=0);io(fd,0x2400,0);close_fd(fd);close_fd(prog);
    emit(&actor);assert(invocations==9);assert(!bpf_link_detach((void *)fds[link]));emit(&actor);assert(invocations==9);
    close_fd(link);assert(!actor.borrows && !allocations);
    /* The return value combines all attached programs, not just the program
     * belonging to a qualified perf event; no early stop skips later BPF. */
    int p1=new_program(),p2=new_program(),f1=open_event(0,-1),f2=open_event(0,-1);
    filter_result=0;
    io(f1,0x40042408,p1);io(f2,0x40042408,p2);io(f1,0x2400,0);io(f2,0x2400,0);
    unsigned before=invocations;emit(&actor);assert(invocations==before+2 && !count(f1) && !count(f2));
    filter_result=1;
    close_fd(f1);close_fd(f2);close_fd(p1);close_fd(p2);assert(!actor.borrows && !allocations);
}
static void pid_views(void)
{
    assert(open_event(142,-1)==-KERNEL_ESRCH);
    int prog=new_program(),fd=open_event(43,-1);
    assert(fd>=0&&other.borrows==1&&!replacement.borrows);
    io(fd,0x40042408,prog);io(fd,0x2400,0);
    /* The lookup boundary now reuses local 43, but an installed event keeps
     * the original task storage, not an integer to resolve on each event. */
    local_other=&replacement;
    emit(&replacement);assert(!count(fd));
    emit(&other);assert(count(fd)==1);
    int newer=open_event(43,-1);assert(newer>=0&&replacement.borrows==1);
    close_fd(fd);close_fd(newer);close_fd(prog);local_other=&other;
    assert(!other.borrows&&!replacement.borrows&&!allocations);
}
static void recursion(void)
{
    int prog=new_program(),fd=open_event(0,-1);
    assert(fd>=0);
    io(fd,0x40042408,prog);io(fd,0x2400,0);
    unsigned before=invocations;
    reenter_vm=1;
    emit(&actor);
    assert(invocations==before+1 && count(fd)==1);
    assert(((struct kernel_bpf_program *)fds[prog])->recursion_misses==1);
    close_fd(fd);close_fd(prog);assert(!allocations);
}
static void attributes(void)
{
    struct perf_attr a={.type=2,.size=sizeof(a),.config=1};
    assert(kernel_bpf_perf_open(&actor,1,0,-1,-1,16)==-KERNEL_EINVAL);
    assert(kernel_bpf_perf_open(&actor,1,0,-1,-1,0)==-KERNEL_EFAULT);
    a.size=8;assert(kernel_bpf_perf_open(&actor,(uintptr_t)&a,0,-1,-1,0)==-KERNEL_E2BIG && a.size==144);
    a.size=sizeof(a);a.flags=UINT64_C(1)<<63;assert(kernel_bpf_perf_open(&actor,(uintptr_t)&a,0,-1,-1,0)==-KERNEL_EINVAL);
    a.flags=0;privileged=0;assert(kernel_bpf_perf_open(&actor,(uintptr_t)&a,0,-1,-1,0)==-KERNEL_EACCES);privileged=1;
    assert(open_event(-1,-1)==-KERNEL_EINVAL && open_event(999,0)==-KERNEL_ESRCH && open_event(0,2)==-KERNEL_ENODEV);
    a.flags=2;assert(kernel_bpf_perf_open(&actor,(uintptr_t)&a,0,-1,-1,0)==-KERNEL_EINVAL);
    assert(!actor.borrows && !allocations);
}

static void cpu_clock(void)
{
    struct perf_attr a={.type=1,.size=sizeof(a),.flags=1|(1U<<5)|(1U<<6)};
    privileged=0;
    assert(kernel_bpf_perf_open(&actor,(uintptr_t)&a,43,-1,-1,0)==-KERNEL_EACCES);
    int fd=kernel_bpf_perf_open(&actor,(uintptr_t)&a,0,-1,-1,8);
    assert(fd>=0 && actor.borrows==1 && !kernel_bpf_trace_active());
    assert(!count(fd));
    actor.scheduled_ns=100;
    io(fd,0x2400,0);
    actor.scheduled_ns=170;
    io(fd,0x2400,0);
    assert(count(fd)==70);
    io(fd,0x2401,0);
    actor.scheduled_ns=210;
    assert(count(fd)==70);
    io(fd,0x2400,0);
    actor.scheduled_ns=300;
    assert(count(fd)==160);
    io(fd,0x2403,0);
    actor.scheduled_ns=370;
    assert(count(fd)==70);
    close_fd(fd);
    assert(!actor.borrows && !other.borrows && !allocations);
    privileged=1;
}

int main(void){attributes();counter_only();lifecycle();pid_views();cpu_clock();recursion();snapshot_close();puts("BPF TRACE HOST PASS ABI targeting count-only snapshot concurrent close recursion CPU clock");return 0;}
