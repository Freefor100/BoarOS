#include <kernel/mm_backend.h>
#include <kernel/memory_object.h>
#include <kernel/futex.h>
#include <kernel/uaccess.h>
#include <kernel/tmpfs.h>
#include <kernel/open_file.h>
#include <kernel/heap.h>
#include <kernel/errno.h>
#include <kernel/file_mapping.h>
#include "../../fs/open_file_internal.h"
#include "../../fs/vfs_objects.h"
#include <assert.h>
#include <stdlib.h>
#include <stdio.h>
#include <pthread.h>
#include <sched.h>
#include <string.h>

extern _Thread_local uint64_t mm_test_context;
void mm_test_attach(unsigned);
unsigned mm_test_parked(unsigned);
static unsigned char pool[16*1024*1024] __attribute__((aligned(16384)));
static struct physical_page_allocator pages;
static struct kernel_heap heap;
static struct kernel_mm parent, child;
static struct kernel_vfs_mount *mount;
static struct kernel_open_file_description *controller;
static struct kernel_mm views[5];
static uint64_t roots[5], target;
static unsigned capture, entered[5], resume, fail_heap, fail_page, capture_allocate;
static _Thread_local unsigned local_tlb_fences;
static _Thread_local int rendezvous_file_read;
static unsigned file_read_fences;
static _Thread_local int private_reader;
static unsigned publication_writers;
static uint64_t parallel_private_address;
enum kernel_heap_status __real_kernel_heap_allocate_zeroed(struct kernel_heap *,size_t,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_allocate_zeroed(struct kernel_heap *h,size_t n,size_t size,void **out)
{
    if (fail_heap && !--fail_heap) return KERNEL_HEAP_STATUS_EMPTY;
    return __real_kernel_heap_allocate_zeroed(h,n,size,out);
}
enum physical_page_status __real_physical_page_allocate(struct physical_page_allocator *,uint64_t *);
enum physical_page_status __wrap_physical_page_allocate(struct physical_page_allocator *a,uint64_t *out)
{
    if (fail_page && !--fail_page) return PHYSICAL_PAGE_STATUS_EMPTY;
    unsigned id=kernel_cpu_current()->hardware_id;
    struct kernel_lock_guard *held=kernel_io_context_current()->locks;
    /* Pause the candidate after an actual pressure retry has dropped its
     * anonymous MM reader, not after every successful page allocation. */
    if (id==1 && __atomic_load_n(&capture_allocate,__ATOMIC_ACQUIRE) &&
        held && held->lock->rank==25 && !held->write)
        return PHYSICAL_PAGE_STATUS_EMPTY;
    enum physical_page_status status=__real_physical_page_allocate(a,out);
    if (!status && id==1 && !kernel_io_context_current()->locks &&
        __atomic_exchange_n(&capture_allocate,0,__ATOMIC_ACQ_REL)) {
        assert(!kernel_cpu_current()->raw_locks);
        __atomic_store_n(&entered[id],1,__ATOMIC_RELEASE);
        while (!(__atomic_load_n(&resume,__ATOMIC_ACQUIRE)&(1U<<id))) sched_yield();
    }
    return status;
}
static enum kernel_uaccess_status results[5];
static unsigned char read_byte(struct kernel_mm *,uint64_t);
static unsigned callback_pause, callback_entered, callback_resume, truncate_done, unmap_done;
void __real_kernel_rwlock_write(struct kernel_rwlock *,struct kernel_lock_guard *);
void __wrap_kernel_rwlock_write(struct kernel_rwlock *lock,struct kernel_lock_guard *guard)
{
    if (private_reader && lock->rank==25)
        __atomic_fetch_add(&publication_writers,1,__ATOMIC_RELAXED);
    if (kernel_cpu_current()->hardware_id==5 && lock->rank==25 &&
        __atomic_exchange_n(&callback_pause,0,__ATOMIC_ACQ_REL)) {
        assert(!kernel_cpu_current()->raw_locks && !kernel_lock_held(&kernel_open_file_node(controller)->io_lock,0));
        __atomic_store_n(&callback_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&callback_resume,__ATOMIC_ACQUIRE)) sched_yield();
    }
    __real_kernel_rwlock_write(lock,guard);
}
static void *truncate_file(void *arg)
{
    (void)arg; mm_test_attach(5);
    assert(!kernel_vfs_ftruncate(&controller->file,BOAROS_PAGE_SIZE));
    __atomic_store_n(&truncate_done,1,__ATOMIC_RELEASE);
    return 0;
}
static void *unmap_child(void *arg)
{
    (void)arg; mm_test_attach(6); mm_test_context=roots[2];
    assert(!kernel_mm_munmap(&child,0x40000,3*BOAROS_PAGE_SIZE));
    __atomic_store_n(&unmap_done,1,__ATOMIC_RELEASE);
    return 0;
}
static void unregister_callback(void)
{
    callback_pause=1; callback_entered=callback_resume=truncate_done=unmap_done=0;
    pthread_t truncator,remover;
    assert(!pthread_create(&truncator,0,truncate_file,0));
    while (!__atomic_load_n(&callback_entered,__ATOMIC_ACQUIRE)) sched_yield();
    struct kernel_mm rejected={0};
    assert(kernel_mm_fork(&rejected,&parent)==KERNEL_MM_STATUS_CONFLICT && rejected.state==KERNEL_MM_EMPTY);
    unsigned parked=mm_test_parked(6);
    assert(!pthread_create(&remover,0,unmap_child,0));
    while (mm_test_parked(6)==parked && !__atomic_load_n(&unmap_done,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!unmap_done && !truncate_done);
    __atomic_store_n(&callback_resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(truncator,0) && !pthread_join(remover,0));
    assert(unmap_done && truncate_done);
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
    mm_test_context=roots[2];
    struct kernel_open_file_description *owner=controller; uint64_t address;
    assert(!kernel_open_file_acquire(owner) && !kernel_mm_mmap_file_private(&child,&owner,
        0x40000,3*BOAROS_PAGE_SIZE,0,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&address));
    mm_test_context=roots[1];
}
static void private_case(void)
{
    uint64_t address; size_t done; unsigned char value=0x37;
    struct kernel_open_file_description *owner=controller;
    assert(!kernel_open_file_acquire(owner) && !kernel_mm_mmap_file_private(&parent,&owner,
        0x80000,3*BOAROS_PAGE_SIZE,0,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&address));
    assert(read_byte(&parent,address)==read_byte(&parent,0x40000));
    struct kernel_mm_mapping p,s;
    assert(!kernel_mm_lookup(&parent,address,&p) && !kernel_mm_lookup(&parent,0x40000,&s) &&
        p.physical_address==s.physical_address && !(p.permissions&KERNEL_MM_WRITE));
    struct kernel_mm clean_child = {0};
    uint64_t child_context;
    assert(!kernel_mm_fork(&clean_child, &parent));
    assert(kernel_mm_lookup(&clean_child, address, &s) == KERNEL_MM_STATUS_NOT_MAPPED);
    assert(!kernel_mm_context(&clean_child, &child_context));
    mm_test_context = child_context;
    assert(read_byte(&clean_child, address) == read_byte(&clean_child, 0x40000));
    mm_test_context = roots[1];
    assert(!kernel_mm_release(&clean_child));
    assert(!kernel_copy_to_user(&parent,address,&value,1,&done) && done==1 && read_byte(&parent,0x40000)!=value);
    value=0x55; assert(!kernel_copy_to_user(&parent,address+2*BOAROS_PAGE_SIZE+100,&value,1,&done));
    assert(!kernel_mm_mprotect(&parent,address,BOAROS_PAGE_SIZE,0));
    struct kernel_mm descendant={0};
    assert(!kernel_mm_fork(&descendant,&parent));
    assert(!kernel_mm_mprotect(&parent,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    uint64_t root; assert(!kernel_mm_context(&descendant,&root)); mm_test_context=root;
    assert(!kernel_mm_mprotect(&descendant,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    assert(read_byte(&descendant,address)==0x37);
    value=0x61; assert(!kernel_copy_to_user(&descendant,address,&value,1,&done));
    mm_test_context=roots[1]; assert(read_byte(&parent,address)==0x37);
    assert(!kernel_vfs_ftruncate(&controller->file,2*BOAROS_PAGE_SIZE+50));
    assert(read_byte(&parent,address+2*BOAROS_PAGE_SIZE+100)==0x55);
    assert(read_byte(&parent,0x40000+2*BOAROS_PAGE_SIZE+100)==0);
    assert(!kernel_vfs_ftruncate(&controller->file,BOAROS_PAGE_SIZE));
    unsigned char out; done=123;
    assert(kernel_copy_from_user(&parent,&out,address+2*BOAROS_PAGE_SIZE+100,1,&done)==KERNEL_UACCESS_STATUS_FAULT && !done);
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
    assert(read_byte(&parent,address+2*BOAROS_PAGE_SIZE+100)==0);
    mm_test_context=0; assert(!kernel_mm_release(&descendant)); mm_test_context=roots[1];
}
static void *access(uint64_t p) { return (void *)(uintptr_t)p; }
static int address_of(const void *p, uint64_t *out) { *out=(uintptr_t)p; return 1; }
void mm_test_fence(uint64_t v, int instructions)
{
    (void)v; assert(!kernel_cpu_current()->raw_locks);
    if (!instructions) local_tlb_fences++;
    if (rendezvous_file_read) {
        rendezvous_file_read = 0;
        __atomic_fetch_add(&file_read_fences, 1, __ATOMIC_RELEASE);
        while (__atomic_load_n(&file_read_fences, __ATOMIC_ACQUIRE) < 2) sched_yield();
    }
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}
int __real_kernel_open_file_prepare_mapping_page(struct kernel_open_file_description *,uint64_t,int,
    struct kernel_open_file_page_preparation *);
int __wrap_kernel_open_file_prepare_mapping_page(struct kernel_open_file_description *file,uint64_t index,int read_window,
    struct kernel_open_file_page_preparation *prepared)
{
    int result=__real_kernel_open_file_prepare_mapping_page(file,index,read_window,prepared);
    unsigned id=kernel_cpu_current()->hardware_id;
    if (!result && id<5 && (__atomic_fetch_and(&capture,~(1U<<id),__ATOMIC_ACQ_REL)&(1U<<id))) {
        assert(!kernel_cpu_current()->raw_locks && !kernel_io_context_current()->locks);
        __atomic_store_n(&entered[id],1,__ATOMIC_RELEASE);
        while (!(__atomic_load_n(&resume,__ATOMIC_ACQUIRE)&(1U<<id))) sched_yield();
    }
    return result;
}
enum kernel_memory_object_status __real_kernel_memory_object_prepare_fault(struct kernel_memory_object *,uint64_t,uint64_t *,int *,int *);
enum kernel_memory_object_status __wrap_kernel_memory_object_prepare_fault(struct kernel_memory_object *object,uint64_t index,uint64_t *physical,int *created,int *pending)
{
    enum kernel_memory_object_status status=__real_kernel_memory_object_prepare_fault(object,index,physical,created,pending);
    unsigned id=kernel_cpu_current()->hardware_id;
    if (!status && id==1 && __atomic_exchange_n(&capture_allocate,0,__ATOMIC_ACQ_REL)) {
        assert(!kernel_cpu_current()->raw_locks && !kernel_io_context_current()->locks);
        __atomic_store_n(&entered[id],1,__ATOMIC_RELEASE);
        while (!(__atomic_load_n(&resume,__ATOMIC_ACQUIRE)&(1U<<id))) sched_yield();
    }
    return status;
}
static void *fault(void *arg)
{
    unsigned id=(unsigned)(uintptr_t)arg; mm_test_attach(id); mm_test_context=roots[id];
    unsigned char byte=(unsigned char)(0x80+id); size_t done;
    results[id]=kernel_copy_to_user(&views[id],target+id,&byte,1,&done);
    assert(done==(results[id]==KERNEL_UACCESS_STATUS_OK?1U:0U));
    return 0;
}
static unsigned char read_byte(struct kernel_mm *mm,uint64_t address)
{
    unsigned char byte; size_t done;
    assert(!kernel_copy_from_user(mm,&byte,address,1,&done) && done==1);
    return byte;
}
static void ready(unsigned id)
{ while (!__atomic_load_n(&entered[id],__ATOMIC_ACQUIRE)) sched_yield(); }
static void first_fault(unsigned actors)
{
    target=0x40000+(actors==2?1:2)*BOAROS_PAGE_SIZE;
    uint64_t before=pages.shared_anon_pages;
    memset(entered,0,sizeof(entered)); resume=0; capture=(1U<<(actors+1))-2;
    pthread_t workers[4];
    for (unsigned id=1; id<=actors; id++) assert(!pthread_create(&workers[id-1],0,fault,(void *)(uintptr_t)id));
    for (unsigned id=1; id<=actors; id++) ready(id);
    assert(pages.shared_anon_pages==before+1);
    __atomic_store_n(&resume,UINT32_MAX,__ATOMIC_RELEASE);
    for (unsigned id=1; id<=actors; id++) assert(!pthread_join(workers[id-1],0) && !results[id]);
    struct kernel_mm_mapping a,b;
    assert(!kernel_mm_lookup(&parent,target,&a) && !kernel_mm_lookup(&child,target,&b) && a.physical_address==b.physical_address);
    for (unsigned id=1; id<=actors; id++) assert(read_byte(&parent,target+id)==0x80+id);
    assert(pages.shared_anon_pages==before+1);
}
static void fault_failures(void)
{
    assert(!kernel_vfs_ftruncate(&controller->file,0));
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
    uint64_t charged=pages.shared_anon_pages; struct kernel_mm_mapping mapping;
    const uint64_t cold=UINT64_C(0x40000000);
    uint64_t cold_address; struct kernel_open_file_description *cold_owner=controller;
    assert(!kernel_open_file_acquire(cold_owner) && !kernel_mm_mmap_file_private(&parent,&cold_owner,
        cold,BOAROS_PAGE_SIZE,2*BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&cold_address));
    for (unsigned kind=0;kind<2;kind++) for (unsigned nth=1;nth<=4;nth++) {
        if (!kind) fail_page=nth; else fail_heap=nth;
        unsigned char value=17; size_t done=123;
        enum kernel_uaccess_status status=kernel_copy_to_user(&parent,cold,&value,1,&done);
        fail_page=fail_heap=0;
        if (status) {
            assert(!done && pages.shared_anon_pages==charged &&
                kernel_mm_lookup(&parent,cold,&mapping)==KERNEL_MM_STATUS_NOT_MAPPED);
        } else {
            assert(done==1 && read_byte(&parent,cold)==17);
            assert(!kernel_vfs_ftruncate(&controller->file,0));
            assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
        }
    }
    /* preparing 期间 fixed 替换必须丢弃旧来源页，不能写入新匿名 VMA。 */
    target=0x40000+2*BOAROS_PAGE_SIZE; memset(entered,0,sizeof(entered)); capture=2; resume=0;
    pthread_t worker; assert(!pthread_create(&worker,0,fault,(void *)(uintptr_t)1)); ready(1);
    uint64_t address;
    assert(!kernel_mm_mmap_anonymous(&parent,target,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&address));
    __atomic_store_n(&resume,2,__ATOMIC_RELEASE); assert(!pthread_join(worker,0));
    assert(!results[1] && read_byte(&parent,target+1)==0x81 && pages.shared_anon_pages==charged);
    struct kernel_open_file_description *owner=controller;
    assert(!kernel_open_file_acquire(owner) && !kernel_mm_mmap_file_private(&parent,&owner,
        0x40000,3*BOAROS_PAGE_SIZE,0,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&address));
}
static void stale_shrink(void)
{
    assert(!kernel_vfs_ftruncate(&controller->file,0));
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
    target=0x40000+2*BOAROS_PAGE_SIZE;
    uint64_t before=pages.shared_anon_pages;
    memset(entered,0,sizeof(entered)); capture=2; resume=0;
    pthread_t worker; assert(!pthread_create(&worker,0,fault,(void *)(uintptr_t)1)); ready(1);
    assert(pages.shared_anon_pages==before+1);
    assert(!kernel_vfs_ftruncate(&controller->file,BOAROS_PAGE_SIZE));
    assert(pages.shared_anon_pages==before);
    __atomic_store_n(&resume,2,__ATOMIC_RELEASE);
    assert(!pthread_join(worker,0) && results[1]==KERNEL_UACCESS_STATUS_FAULT);
    assert(pages.shared_anon_pages==before);
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
    assert(read_byte(&parent,target)==0);
    mm_test_context=roots[2];
    assert(read_byte(&child,target)==0);
    mm_test_context=roots[1];
}
/* 同一叶表的最后一个resident由truncate移除，VMA完全不变。
 * 暂停点持有真实候选页引用，不能用人为删PTE代替文件回调。 */
static void adjacent_table_removal(void)
{
    struct kernel_open_file_description *other=0;
    int error;
    assert(!kernel_open_file_create_mode(&heap,mount,"/adjacent-target",0600,&other,&error) && !error);
    other->open_flags=2;
    assert(!kernel_vfs_ftruncate(&other->file,BOAROS_PAGE_SIZE));
    const uint64_t base=UINT64_C(0x80000000);
    for (unsigned kind=0;kind<3;kind++) for (unsigned outcome=0;outcome<4;outcome++) {
        assert(!kernel_vfs_ftruncate(&controller->file,BOAROS_PAGE_SIZE));
        uint64_t mapped;
        struct kernel_open_file_description *owner=controller;
        assert(!kernel_open_file_acquire(owner) && !kernel_mm_mmap_file_private(&parent,&owner,
            base,BOAROS_PAGE_SIZE,0,KERNEL_MM_READ|KERNEL_MM_WRITE,
            KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&mapped));
        target=base+BOAROS_PAGE_SIZE;
        if (kind<2) assert(!kernel_mm_mmap_anonymous(&parent,target,BOAROS_PAGE_SIZE,
            KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED|(kind?KERNEL_MM_MAP_SHARED:0),&mapped));
        else {
            owner=other;
            assert(!kernel_open_file_acquire(owner) && !kernel_mm_mmap_file_private(&parent,&owner,
                target,BOAROS_PAGE_SIZE,0,KERNEL_MM_READ|KERNEL_MM_WRITE,
                KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&mapped));
        }
        (void)read_byte(&parent,base);
        struct kernel_vma before,after;
        memset(entered,0,sizeof(entered)); resume=0;
        capture=kind==2?2:0; capture_allocate=kind<2;
        pthread_t worker;
        assert(!pthread_create(&worker,0,fault,(void *)(uintptr_t)1)); ready(1);
        /* The first anonymous fault can mark its VMA before it parks.
         * Compare the two sides of the truncate itself. */
        assert(!kernel_mm_vma_lookup(&parent,target,&before));
        assert(!kernel_vfs_ftruncate(&controller->file,0));
        assert(!kernel_mm_vma_lookup(&parent,target,&after) && !memcmp(&before,&after,sizeof(before)));
        struct kernel_mm_mapping mapping;
        assert(kernel_mm_lookup(&parent,base,&mapping)==KERNEL_MM_STATUS_NOT_MAPPED);
        if (outcome==1) fail_page=1;
        if (outcome==2) {
            unsigned char byte=0x44; size_t done;
            assert(!kernel_copy_to_user(&parent,target,&byte,1,&done) && done==1);
        }
        if (outcome==3) assert(!kernel_mm_mmap_anonymous(&parent,target,BOAROS_PAGE_SIZE,
            KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&mapped));
        __atomic_store_n(&resume,2,__ATOMIC_RELEASE);
        assert(!pthread_join(worker,0)); fail_page=0;
        if (outcome==1) assert(results[1]==KERNEL_UACCESS_STATUS_FAULT &&
            kernel_mm_lookup(&parent,target,&mapping)==KERNEL_MM_STATUS_NOT_MAPPED);
        else assert(!results[1] && read_byte(&parent,target+1)==0x81);
        assert(!kernel_mm_munmap(&parent,base,2*BOAROS_PAGE_SIZE));
        assert(!physical_page_allocator_audit(&pages));
        fprintf(stderr,"adjacent table removal kind=%u outcome=%u OK\n",kind,outcome);
    }
    assert(!kernel_open_file_release(&other) && !kernel_vfs_unlink(mount,"/adjacent-target"));
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
}
static void futex_key_lifetime(void)
{
    struct kernel_open_file_description *file = 0;
    int error;
    assert(!kernel_open_file_create_mode(&heap,mount,"/futex-key",0600,&file,&error) && !error);
    file->open_flags = 2;
    assert(!kernel_vfs_ftruncate(&file->file,2*BOAROS_PAGE_SIZE));
    struct kernel_vfs_node *node = kernel_open_file_node(file);
    uint64_t addresses[2];
    struct kernel_futex_key keys[2];
    for (unsigned i=0; i<2; i++) {
        struct kernel_open_file_description *source = file;
        assert(!kernel_open_file_acquire(source));
        assert(!kernel_mm_mmap_file_private(&parent,&source,0,BOAROS_PAGE_SIZE,
            BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_SHARED,&addresses[i]));
        assert(!kernel_mm_prepare_futex(&parent,(uint64_t[]){addresses[i]+12},1,1,0,0,&keys[i],0));
        assert(keys[i].kind==KERNEL_FUTEX_KEY_SHARED_FILE && keys[i].file_node==node &&
               keys[i].offset==BOAROS_PAGE_SIZE+12);
    }
    assert(keys[0].identity==keys[1].identity && addresses[0]!=addresses[1]);
    assert(!kernel_vfs_unlink(mount,"/futex-key"));
    for (unsigned i=0; i<2; i++) assert(!kernel_mm_munmap(&parent,addresses[i],BOAROS_PAGE_SIZE));
    assert(!kernel_open_file_release(&file));
    assert(node->references==2); /* 最后两个映射及 OFD 已结束，仅 key 持有 inode。 */
    assert(!kernel_vfs_node_release(&keys[0].file_node) && node->references==1);
    assert(!kernel_vfs_node_release(&keys[1].file_node));

    /* 冷共享页取身份可能真实分配失败；不发布后备引用，之后仍可正常解除映射。 */
    uint64_t cold;
    assert(!kernel_mm_mmap_anonymous(&parent,0,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_SHARED,&cold));
    size_t capacity=physical_page_total(&pages), count=0;
    uint64_t *held=malloc(capacity*sizeof(*held));
    assert(held);
    while (count<capacity && !physical_page_allocate(&pages,&held[count])) count++;
    struct kernel_futex_key failed={0};
    assert(kernel_mm_prepare_futex(&parent,&cold,1,1,0,0,&failed,0)==KERNEL_MM_STATUS_NO_MEMORY);
    assert(!failed.identity && !failed.shared_object);
    while (count) assert(!physical_page_release(&pages,held[--count]));
    free(held);
    assert(!kernel_mm_munmap(&parent,cold,BOAROS_PAGE_SIZE));
}

/* A present file translation still needs a local flush after a hardware
 * fault. Both readers must reach their own flush before either returns. */
static void *private_first_reader(void *opaque)
{
    unsigned index=(unsigned)(uintptr_t)opaque;
    mm_test_attach(index+8);
    mm_test_context=roots[1];
    private_reader=1;
    assert(!kernel_mm_resolve_user_fault(&parent,parallel_private_address+(index+1)*BOAROS_PAGE_SIZE,KERNEL_MM_READ));
    private_reader=0;
    return NULL;
}
static _Thread_local unsigned cow_view_pause;
static unsigned cow_view_entered,cow_view_resume;
static uint64_t cow_upgrade_address;
void __real_kernel_lock_release(struct kernel_lock_guard *);
void __wrap_kernel_lock_release(struct kernel_lock_guard *guard)
{
    int pause=cow_view_pause && guard->lock && guard->lock->rank==31;
    __real_kernel_lock_release(guard);
    if (pause) {
        cow_view_pause=0;
        __atomic_store_n(&cow_view_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&cow_view_resume,__ATOMIC_ACQUIRE)) sched_yield();
    }
}
static void *cow_permission_fault(void *unused)
{
    (void)unused;mm_test_attach(11);mm_test_context=roots[1];
    cow_view_pause=1;
    assert(!kernel_mm_resolve_user_fault(&parent,cow_upgrade_address,KERNEL_MM_WRITE));
    return NULL;
}
static void cow_permission_upgrade(void)
{
    assert(!kernel_mm_mmap_anonymous(&parent,0x1c0000,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED,&cow_upgrade_address));
    unsigned char value=0x57;size_t copied;
    assert(!kernel_copy_to_user(&parent,cow_upgrade_address,&value,1,&copied) && copied==1);
    struct kernel_mm copy={0};
    assert(!kernel_mm_fork(&copy,&parent));
    mm_test_context=0;assert(!kernel_mm_release(&copy));mm_test_context=roots[1];
    pthread_t writer;assert(!pthread_create(&writer,NULL,cow_permission_fault,NULL));
    while (!__atomic_load_n(&cow_view_entered,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!kernel_mm_mprotect(&parent,cow_upgrade_address,BOAROS_PAGE_SIZE,
        KERNEL_MM_READ|KERNEL_MM_WRITE|KERNEL_MM_EXECUTE));
    __atomic_store_n(&cow_view_resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(writer,NULL));
    struct kernel_mm_mapping mapping;
    assert(!kernel_mm_lookup(&parent,cow_upgrade_address,&mapping) &&
        (mapping.permissions&(KERNEL_MM_WRITE|KERNEL_MM_EXECUTE))==(KERNEL_MM_WRITE|KERNEL_MM_EXECUTE));
    assert(!kernel_mm_resolve_user_fault(&parent,cow_upgrade_address,KERNEL_MM_EXECUTE));
    assert(read_byte(&parent,cow_upgrade_address)==value);
    assert(!kernel_mm_munmap(&parent,cow_upgrade_address,BOAROS_PAGE_SIZE));
    puts("In-place COW retries an old VMA after concurrent executable permission publication");
}
/* A remote user-page borrower must not stop anonymous stack commits. */
static unsigned permission_pin_entered,permission_pin_release;
static void *permission_borrower(void *unused)
{
    (void)unused;
    mm_test_attach(10);mm_test_context=roots[1];
    struct kernel_mm_user_pin pin={0};
    assert(!kernel_mm_pin_user_page(&parent,0x40000,KERNEL_MM_READ,&pin));
    __atomic_store_n(&permission_pin_entered,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&permission_pin_release,__ATOMIC_ACQUIRE)) sched_yield();
    kernel_mm_unpin_user_page(&pin);
    return NULL;
}
static void anonymous_permission_commits(void)
{
    uint64_t address;
    assert(!kernel_mm_mmap_anonymous(&parent,0x180000,2*BOAROS_PAGE_SIZE,0,
        KERNEL_MM_MAP_FIXED,&address));
    pthread_t borrower;
    assert(!pthread_create(&borrower,NULL,permission_borrower,NULL));
    while (!__atomic_load_n(&permission_pin_entered,__ATOMIC_ACQUIRE)) sched_yield();
    unsigned before=local_tlb_fences;
    assert(!kernel_mm_mprotect(&parent,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    assert(!kernel_mm_mprotect(&parent,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    assert(local_tlb_fences==before);
    __atomic_store_n(&permission_pin_release,1,__ATOMIC_RELEASE);
    assert(!pthread_join(borrower,NULL));
    unsigned char value=0x9a; size_t copied;
    assert(!kernel_copy_to_user(&parent,address,&value,1,&copied) && copied==1);
    assert(read_byte(&parent,address)==value);
    assert(!kernel_mm_mprotect(&parent,address,BOAROS_PAGE_SIZE,0));
    struct kernel_mm_user_pin rejected={0};
    assert(kernel_mm_pin_user_page(&parent,address,KERNEL_MM_READ,&rejected)!=KERNEL_MM_STATUS_OK && !rejected.page);
    assert(!kernel_mm_mprotect(&parent,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    assert(read_byte(&parent,address)==value);
    assert(!kernel_mm_munmap(&parent,address,2*BOAROS_PAGE_SIZE));
    puts("Anonymous permission additions preserve a remote user's borrow without empty TLB flushes; revocation and contents retained");
}
static void parallel_private_faults(void)
{
    struct kernel_open_file_description *owner=controller;
    assert(!kernel_open_file_acquire(owner));
    assert(!kernel_mm_mmap_file_private(&parent,&owner,0xc0000,3*BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ,KERNEL_MM_MAP_FIXED,&parallel_private_address));
    /* Reserve the resident table with a real fault; the following first
     * faults must not exclude a reader already using this same MM. */
    assert(!kernel_mm_resolve_user_fault(&parent,parallel_private_address,KERNEL_MM_READ));
    pthread_t readers[2];
    for(unsigned i=0;i<2;i++)assert(!pthread_create(&readers[i],NULL,private_first_reader,(void *)(uintptr_t)i));
    for(unsigned i=0;i<2;i++)assert(!pthread_join(readers[i],NULL));
    assert(publication_writers==0);
    struct kernel_mm_mapping a,b;
    assert(!kernel_mm_lookup(&parent,parallel_private_address+BOAROS_PAGE_SIZE,&a));
    assert(!kernel_mm_lookup(&parent,parallel_private_address+2*BOAROS_PAGE_SIZE,&b));
    assert(a.physical_address!=b.physical_address && !(a.permissions&KERNEL_MM_WRITE) && !(b.permissions&KERNEL_MM_WRITE));
    assert(!kernel_mm_munmap(&parent,parallel_private_address,3*BOAROS_PAGE_SIZE));
    puts("private file first faults publish under shared MM permission and return all page owners");
}
static void *resident_file_fault(void *argument)
{
    unsigned id = (unsigned)(uintptr_t)argument;
    mm_test_attach(id);
    mm_test_context = roots[1];
    rendezvous_file_read = 1;
    assert(!kernel_mm_resolve_user_fault(&parent, 0x40000, KERNEL_MM_READ));
    assert(!rendezvous_file_read);
    return NULL;
}

int main(void)
{
    mm_test_attach(0);
    struct boot_memory_layout layout={0}; layout.usable_count=1;
    layout.usable[0].base=(uintptr_t)pool; layout.usable[0].size=sizeof(pool);
    assert(!physical_page_allocator_init(&pages,&layout) &&
           !physical_page_allocator_bind_access(&pages,access) && !physical_page_allocator_finalize(&pages));
    assert(!kernel_heap_init(&heap,&pages,address_of));
    struct arch_mmu_page_table kernel={0}; struct arch_mmu_user_space space={0};
    assert(!riscv_sv39_page_table_init(&kernel,&pages)); kernel.state=ARCH_MMU_STATE_ACTIVE;
    uint64_t baseline=physical_page_available(&pages);
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel) && !kernel_mm_create(&parent,&space) && !kernel_mm_vma_enable(&parent,&heap));
    assert(!kernel_mm_brk_initialize(&parent,0x10000,0x20000) && !kernel_mm_context(&parent,&mm_test_context));
    assert(!kernel_tmpfs_create(&heap,0,"nr_blocks=8",&mount));
    int error;
    assert(!kernel_open_file_create_mode(&heap,mount,"/mapping",0600,&controller,&error) && !error);
    controller->open_flags=2;
    assert(!kernel_vfs_ftruncate(&controller->file,3*BOAROS_PAGE_SIZE));
    uint64_t mapped;
    struct kernel_open_file_description *source=controller;
    assert(!kernel_open_file_acquire(source));
    fail_heap=1;
    assert(kernel_mm_mmap_file_private(&parent,&source,0x40000,3*BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&mapped)==KERNEL_MM_STATUS_NO_MEMORY && source);
    struct kernel_mm_mapping absent;
    assert(kernel_mm_lookup(&parent,0x40000,&absent)==KERNEL_MM_STATUS_NOT_MAPPED &&
        !kernel_open_file_node(controller)->mapping_state);
    assert(!kernel_mm_mmap_file_private(&parent,&source,0x40000,3*BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED|KERNEL_MM_MAP_SHARED,&mapped) && !source && mapped==0x40000);
    /* 初次状态 OOM 必须在 VMA/登记发布之前失败，OFD 引用仍归调用者。 */
    /* 真实tmpfs来源已经受其实例预算约束；旧实现无条件拒绝文件域。 */
    assert(kernel_mm_check_task_domain(&parent)==KERNEL_MM_STATUS_OK);
    assert(!kernel_mm_fork(&child,&parent));
    for (unsigned id=1; id<=4; id++) {
        assert(!kernel_mm_acquire(&views[id],id==2 || id==4 ? &child : &parent));
        assert(!kernel_mm_context(&views[id],&roots[id]));
    }
    unsigned char byte=0x73; size_t done;
    assert(!kernel_copy_to_user(&parent,mapped,&byte,1,&done) && done==1);
    unsigned before_fences=local_tlb_fences;
    assert(!kernel_mm_resolve_user_fault(&parent,mapped,KERNEL_MM_READ));
    assert(local_tlb_fences==before_fences+1);
    pthread_t readers[2];
    for (unsigned i=0; i<2; i++)
        assert(!pthread_create(&readers[i], NULL, resident_file_fault, (void *)(uintptr_t)(i+1)));
    for (unsigned i=0; i<2; i++) assert(!pthread_join(readers[i], NULL));
    assert(file_read_fences == 2);
    puts("two same-MM file readers complete their concurrent resident translation flushes");
    uint64_t child_root; assert(!kernel_mm_context(&child,&child_root)); mm_test_context=child_root;
    byte=0; assert(!kernel_copy_from_user(&child,&byte,mapped,1,&done) && done==1 && byte==0x73);
    mm_test_context=roots[1];
    futex_key_lifetime();
    first_fault(2); first_fault(4); adjacent_table_removal(); stale_shrink(); fault_failures(); unregister_callback(); private_case(); cow_permission_upgrade(); anonymous_permission_commits();
    parallel_private_faults();
    mm_test_context=0;
    for (unsigned id=1; id<=4; id++) assert(!kernel_mm_release(&views[id]));
    assert(!kernel_mm_release(&child) && !kernel_mm_release(&parent));
    assert(!kernel_open_file_release(&controller) && !controller && !kernel_vfs_unmount(mount));
    struct kernel_heap_statistics stats; kernel_heap_get_statistics(&heap,&stats);
    assert(!stats.live_allocations && !stats.current_pages && physical_page_available(&pages)==baseline);
    assert(!physical_page_allocator_audit(&pages));
    puts("file MM: real tmpfs source, fork sharing and final owners OK");
    return 0;
}
