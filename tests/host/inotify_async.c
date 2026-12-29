/* Real enqueue/merge/overflow and mark traversal, with only host boundaries. */
#include "../../fs/inotify.c"
#include "../../kernel/sched/private.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <kernel/time.h>

_Thread_local uintptr_t sync_test_irq=2;
static _Thread_local struct kernel_cpu cpu={.initialized=KERNEL_CPU_INITIALIZED};
static struct kernel_heap heap;
static struct kernel_uid_account account={.references=1};
static unsigned allocations,async_count,poll_count,hold,entered,resume,close_done;
void *sync_test_cpu(void){return &cpu;}
void *sync_test_current_task(void){return NULL;}
void kernel_cpu_flush_notifications(void){assert(!cpu.outbound);}
void kernel_assert_can_block(void){assert(!cpu.raw_locks);}
void kernel_preempt_disable(void){assert(!cpu.raw_locks);cpu.preempt_depth++;}
void kernel_preempt_enable(void){assert(!cpu.raw_locks&&cpu.preempt_depth);cpu.preempt_depth--;}
void kernel_heap_release(struct kernel_heap *h,void *p)
{assert(h==&heap&&p&&!cpu.raw_locks);__atomic_fetch_sub(&allocations,1,__ATOMIC_RELAXED);free(p);}
void kernel_uid_account_put(struct kernel_uid_account *a)
{assert(a==&account&&a->references>1);__atomic_fetch_sub(&a->references,1,__ATOMIC_RELAXED);}
struct kernel_wait_record *kernel_wait_record_of(struct kernel_task *t){(void)t;abort();}
struct kernel_wait_node *kernel_wait_default_node(struct kernel_task *t){(void)t;abort();}
struct kernel_task *kernel_wait_current_task(void){return NULL;}
int kernel_wait_backend_initialized(void){return 1;}
void kernel_wait_backend_notify(struct kernel_task *t,uint32_t reason){(void)t;(void)reason;abort();}
void kernel_wait_backend_ready(struct kernel_task *t){(void)t;abort();}
void kernel_wait_backend_quiesce(void){sched_yield();}
void kernel_wait_backend_commit(struct kernel_task *t,uint64_t d,int i){(void)t;(void)d;(void)i;abort();}
enum kernel_scheduler_status kernel_wait_backend_switch_locked(struct kernel_task *t,struct kernel_raw_guard *g)
{(void)t;(void)g;abort();}
uint64_t kernel_wait_backend_time(void){return 0;}
int kernel_wait_backend_signal(struct kernel_task *t){(void)t;return 0;}
enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns,uint64_t *deadline)
{*deadline=ns;return 0;}
enum kernel_uaccess_status kernel_copy_to_user(struct kernel_mm *mm,uint64_t to,const void *from,size_t size,size_t *copied)
{(void)mm;assert(!cpu.raw_locks);memcpy((void *)(uintptr_t)to,from,size);*copied=size;return 0;}
static void *allocate(size_t size)
{void *p=calloc(1,size);assert(p);__atomic_fetch_add(&allocations,1,__ATOMIC_RELAXED);return p;}
enum kernel_heap_status kernel_heap_allocate(struct kernel_heap *h,size_t size,void **out)
{
    assert(h==&heap&&!cpu.raw_locks);
    *out=allocate(size);
    return KERNEL_HEAP_STATUS_OK;
}
static int fail_block;
enum kernel_heap_status kernel_heap_allocate_nosleep(struct kernel_heap *h,size_t size,void **out)
{
    assert(!cpu.raw_locks);
    return fail_block ? KERNEL_HEAP_STATUS_EMPTY : kernel_heap_allocate(h,size,out);
}
static struct inotify_group *new_group(void)
{
    struct inotify_group *g=allocate(sizeof(*g));g->heap=&heap;g->references=1;g->account=&account;
    g->limit=kernel_inotify_limit_get(KERNEL_INOTIFY_MAX_EVENTS);
    assert(!reserve_instance(&account));account.references++;
    kernel_wait_queue_init(&g->queue);kernel_wait_queue_init(&g->async_events);return g;
}
static int new_mark(struct inotify_group *g,struct kernel_vfs_instance *instance,uint64_t inode,unsigned mask)
{
    struct inotify_mark *m=allocate(sizeof(*m));memset(m,0xa5,sizeof(*m));m->heap=&heap;
    struct event_block *first=g->first ? NULL : allocate(sizeof(*first));
    if (first) memset(first,0xa5,sizeof(*first));
    KERNEL_RAW_SCOPE(guard,&notify_lock);
    if (!g->first) {
        struct event_block *none=NULL;
        unsigned previous=g->next_wd;
        assert(watch_install(g,instance,inode,mask,m,&none)==-KERNEL_ENOMEM);
        assert(!g->marks && !g->mark_count && g->next_wd==previous);
    }
    int wd=watch_install(g,instance,inode,mask,m,&first);
    assert(!first);
    assert(wd>0);
    return wd;
}
static void notified(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{
    assert(!cpu.raw_locks&&reason==KERNEL_WAIT_WOKEN&&event==KERNEL_ASYNC_POLL_IN);
    __atomic_fetch_add(&async_count,1,__ATOMIC_RELAXED);
    if (node->context && __atomic_load_n(&hold,__ATOMIC_ACQUIRE)) {
        __atomic_store_n(&entered,1,__ATOMIC_RELEASE);
        while(!__atomic_load_n(&resume,__ATOMIC_ACQUIRE))sched_yield();
    }
}
static void polled(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{(void)node;assert(!cpu.raw_locks&&reason==KERNEL_WAIT_WOKEN&&!event);poll_count++;}
static void subscribe(struct inotify_group *g,struct kernel_wait_node *node,void *context)
{kernel_wait_node_init_callback(node,notified,context);kernel_wait_queue_add(&g->async_events,node);}
static void accepted_events(void)
{
    struct kernel_vfs_instance instance={0};struct inotify_group *g=new_group();
    struct kernel_wait_node node={0},poll={0};subscribe(g,&node,NULL);
    kernel_wait_node_init_callback(&poll,polled,NULL);kernel_wait_queue_add(&g->queue,&poll);
    new_mark(g,&instance,11,VFS_NOTIFY_ACCESS|VFS_NOTIFY_MODIFY);
    emit(&instance,11,VFS_NOTIFY_ACCESS,0,NULL,0);assert(async_count==1&&poll_count==1);
    emit(&instance,11,VFS_NOTIFY_ACCESS,0,NULL,0);assert(async_count==1&&poll_count==1);
    emit(&instance,11,VFS_NOTIFY_MODIFY,0,NULL,0);assert(async_count==2&&poll_count==2);
    for(unsigned cookie=1;!g->overflow;cookie++)emit(&instance,11,VFS_NOTIFY_MODIFY,cookie,NULL,0);
    assert(g->queued==16385 && g->used==16385*sizeof(struct notify_event));
    unsigned count=async_count;
    emit(&instance,11,VFS_NOTIFY_ACCESS,0,NULL,0);assert(async_count==count);
    assert(!kernel_wait_node_remove_sync(&node)&&!kernel_wait_node_remove_sync(&poll));release_group(g);
    assert(!instance.notify_marks&&!account.inotify_marks&&!allocations);
    g=new_group();node=(struct kernel_wait_node){0};poll=(struct kernel_wait_node){0};subscribe(g,&node,NULL);
    kernel_wait_node_init_callback(&poll,polled,NULL);kernel_wait_queue_add(&g->queue,&poll);
    new_mark(g,&instance,12,VFS_NOTIFY_ACCESS|IN_ONESHOT);
    count=async_count;unsigned polls=poll_count;
    emit(&instance,12,VFS_NOTIFY_ACCESS,0,NULL,0);
    assert(async_count==count+2&&poll_count==polls+1&&!g->marks&&!instance.notify_marks);
    assert(!kernel_wait_node_remove_sync(&node)&&!kernel_wait_node_remove_sync(&poll));release_group(g);
    assert(!allocations&&account.references==1&&!account.inotify_groups);
}
static void limits_and_dequeue(void)
{
    struct kernel_vfs_instance instance={0};
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_EVENTS,300);
    struct inotify_group *g=new_group();
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_EVENTS,0);
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_INSTANCES,1);
    assert(reserve_instance(&account)==-KERNEL_EMFILE && account.inotify_groups==1);
    int wd=new_mark(g,&instance,11,VFS_NOTIFY_ACCESS);
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_WATCHES,0);
    {
        KERNEL_RAW_SCOPE(guard,&notify_lock);
        assert(watch_install(g,&instance,11,VFS_NOTIFY_ACCESS,NULL,NULL)==wd);
        assert(watch_install(g,&instance,12,VFS_NOTIFY_ACCESS,NULL,NULL)==-KERNEL_ENOSPC);
    }
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_WATCHES,65536);
    for (unsigned i=0;i<302;i++) emit(&instance,11,VFS_NOTIFY_ACCESS,i,"file",0);
    assert(g->queued==301 && g->used==300*32+16 && g->overflow);
    struct {struct notify_event event;char name[16];} entries[301];
    struct kernel_uaccess_iovec iov={.base=(uintptr_t)entries,.length=sizeof(entries)};
    struct kernel_uaccess_iov_cursor cursor={&iov,1,0,0};
    assert(read_events(g,NULL,&cursor,31,IN_NONBLOCK)==-KERNEL_EINVAL && g->queued==301);
    assert(read_events(g,NULL,&cursor,sizeof(entries),IN_NONBLOCK)==300*32+16);
    for(unsigned i=0;i<300;i++)
        assert(entries[i].event.cookie==i && entries[i].event.len==16 && !strcmp(entries[i].name,"file"));
    assert(entries[300].event.mask==IN_Q_OVERFLOW && entries[300].event.wd==-1);
    assert(!g->used && !g->queued && !g->overflow && g->first==g->tail);
    fail_block=1;
    for(unsigned i=0;i<300;i++) emit(&instance,11,VFS_NOTIFY_ACCESS,i,NULL,0);
    assert(g->overflow && g->first==g->tail && g->used==sizeof(g->first->data));
    fail_block=0;
    release_group(g);
    g=new_group();
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_INSTANCES,128);
    new_mark(g,&instance,11,VFS_NOTIFY_ACCESS);
    emit(&instance,11,VFS_NOTIFY_ACCESS,0,NULL,0);
    assert(g->overflow && g->queued==1);
    release_group(g);
    kernel_inotify_limit_set(KERNEL_INOTIFY_MAX_EVENTS,16384);
    assert(!allocations&&!instance.notify_marks&&!account.inotify_marks);
}
struct close_args {struct inotify_group *b,*c;struct kernel_wait_node *bn,*cn;};
static void *close_successors(void *p)
{
    struct close_args *a=p;
    assert(!kernel_wait_node_remove_sync(a->bn));release_group(a->b);
    assert(!kernel_wait_node_remove_sync(a->cn));release_group(a->c);
    __atomic_store_n(&close_done,1,__ATOMIC_RELEASE);return NULL;
}
static void *emit_first(void *p){emit(p,21,VFS_NOTIFY_ACCESS,0,NULL,0);return NULL;}
static void concurrent_retirement(void)
{
    struct kernel_vfs_instance instance={0};struct inotify_group *a=new_group(),*b=new_group(),*c=new_group();
    struct kernel_wait_node an={0},bn={0},cn={0};subscribe(a,&an,(void *)(uintptr_t)1);subscribe(b,&bn,NULL);subscribe(c,&cn,NULL);
    new_mark(c,&instance,21,VFS_NOTIFY_ACCESS);new_mark(b,&instance,21,VFS_NOTIFY_ACCESS);new_mark(a,&instance,21,VFS_NOTIFY_ACCESS);
    unsigned count=async_count;hold=1;pthread_t emitting,closing;
    assert(!pthread_create(&emitting,NULL,emit_first,&instance));
    while(!__atomic_load_n(&entered,__ATOMIC_ACQUIRE))sched_yield();
    struct close_args args={b,c,&bn,&cn};assert(!pthread_create(&closing,NULL,close_successors,&args));
    while(!__atomic_load_n(&close_done,__ATOMIC_ACQUIRE))sched_yield();
    assert(instance.notify_marks==1&&account.inotify_groups==3&&account.inotify_marks==1);
    __atomic_store_n(&resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(emitting,NULL)&&!pthread_join(closing,NULL));
    assert(async_count==count+1&&account.inotify_groups==1&&account.inotify_marks==1);
    assert(!kernel_wait_node_remove_sync(&an));release_group(a);
    assert(!allocations&&account.references==1&&!account.inotify_groups&&!account.inotify_marks&&!instance.notify_marks);
}
static void colliding_descriptors(void)
{
    struct kernel_vfs_instance instance={0},mounted={0};
    struct inotify_group *g=new_group(),*other=new_group();
    int wds[IN_WD_MAX_CHAIN+4];
    unsigned count=sizeof(wds)/sizeof(wds[0]);
    for (unsigned i=0;i<count;i++) {
        /* Simulate gaps left by prior removals while keeping the low bits equal. */
        g->next_wd=i*IN_WD_BUCKETS;
        unsigned mask=VFS_NOTIFY_ACCESS;
        if (i==count-1) mask|=IN_ONESHOT;
        wds[i]=new_mark(g,i==count-2?&mounted:&instance,100+i,mask);
    }
    int other_wd=new_mark(other,&instance,100,VFS_NOTIFY_ACCESS);
    assert(other_wd==wds[0]);
    assert(watch_remove(g,wds[count-3])==0);
    assert(watch_remove(g,wds[count-3])==-KERNEL_EINVAL);
    assert(watch_remove(g,wds[0])==0 && watch_remove(other,other_wd)==0);
    emit(&instance,100+count-1,VFS_NOTIFY_ACCESS,0,NULL,0);
    assert(watch_remove(g,wds[count-1])==-KERNEL_EINVAL);
    unmount(&mounted);
    assert(watch_remove(g,wds[count-2])==-KERNEL_EINVAL);
    assert(instance.notify_marks==count-4 && !mounted.notify_marks);
    release_group(g);release_group(other);
    assert(!allocations&&account.references==1&&!account.inotify_groups&&!account.inotify_marks&&!instance.notify_marks);
}
static void fdinfo_filesystem(struct kernel_vfs_instance *instance,unsigned char id[16])
{
    (void)instance;
    memset(id,0x4a,16);
}
static void fdinfo_rows(void)
{
    const struct kernel_vfs_export_ops export={.type=KERNEL_VFS_HANDLE_EXT4,.filesystem=fdinfo_filesystem};
    const struct kernel_vfs_backend backend={.export=&export};
    struct kernel_vfs_instance instance={.ops=&backend,.device_id=0x801};
    struct inotify_group *group=new_group();
    for (unsigned inode=1;inode<=12;inode++)
        assert(new_mark(group,&instance,inode,IN_EXCL_UNLINK|IN_ONESHOT|VFS_NOTIFY_ACCESS)==(int)inode);

    struct inotify_fdinfo_cursor cursor={.mark=group->marks};
    group->fdinfo=&cursor;
    assert(!watch_remove(group,12) && cursor.mark->wd==11);
    assert(!watch_remove(group,11) && cursor.mark->wd==10);
    group->fdinfo=NULL;

    struct kernel_open_file_description file={.device_instance=group};
    char *text=allocate(16);
    memcpy(text,"pos:\t0\n",7);
    size_t length=7;
    assert(!kernel_inotify_fdinfo(&file,&heap,&text,&length));
    assert(length>512 && !strncmp(text,"pos:\t0\n",7));
    assert(strstr(text,"inotify wd:a ino:a sdev:800001 mask:84000001 ignored_mask:0 "));
    assert(strstr(text,"fhandle-bytes:20 fhandle-type:4241 f_handle:"));
    assert(strstr(text,"inotify wd:1 ino:1 ") && !strstr(text,"inotify wd:b "));
    unsigned lines=0;
    for (const char *p=text; (p=strchr(p,'\n')); p++) lines++;
    assert(lines==11 && !group->fdinfo);
    kernel_heap_release(&heap,text);
    release_group(group);

    instance.device_id=UINT32_MAX;
    group=new_group();
    group->next_wd=INT32_MAX-1;
    assert(new_mark(group,&instance,UINT64_MAX,IN_EXCL_UNLINK|IN_ONESHOT|IN_EVENTS)==INT32_MAX);
    file.device_instance=group;
    text=allocate(1);
    length=0;
    assert(!kernel_inotify_fdinfo(&file,&heap,&text,&length));
    assert(strstr(text,"inotify wd:7fffffff ino:ffffffffffffffff sdev:ffffffff mask:84000fff"));
    kernel_heap_release(&heap,text);
    release_group(group);
    assert(!allocations&&!instance.notify_marks&&!account.inotify_marks);
}
int main(void)
{
    kernel_wait_domain_init();accepted_events();limits_and_dequeue();concurrent_retirement();colliding_descriptors();fdinfo_rows();
    puts("PASS inotify: event cadence, poll dedup, descriptor retirement and fdinfo");
}
