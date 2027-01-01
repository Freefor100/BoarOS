#include <kernel/files.h>
#include <kernel/credentials.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/mm_backend.h>
#include <kernel/memory_object.h>
#include <kernel/page_cache.h>
#include <kernel/posix_acl.h>
#include <kernel/tmpfs.h>
#include <kernel/task.h>
#include <kernel/uaccess.h>
#include <kernel/block.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/futex.h>
#include <kernel/time.h>
#include <ext4.h>
#include <ext4_bcache.h>
#ifdef TEST_RESERVE_ROLLBACK
#include <ext4_fs.h>
#include <ext4_extent.h>
#endif
#include "../../fs/lwext4_port.h"
#include <kernel/file_mapping.h>
#include <kernel/irq.h>
#include "../../fs/files/private.h"
#include "../../fs/open_file_internal.h"
#include "../../fs/pipe_internal.h"
#include "../../fs/vfs_internal.h"
#include "../../fs/vfs_objects.h"
#include "../../kernel/sched/private.h"
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <linux/stat.h>

void mm_test_attach(unsigned);
void mm_test_bind(struct kernel_mm *);
void mm_test_bind_files(struct kernel_files *);
void mm_test_finish(void);
void mm_test_activate_task(void);
extern _Thread_local uint64_t mm_test_context;
static unsigned watch_memory_staging,memory_staging_calls;
static _Thread_local unsigned directory_scratch_fail;
static unsigned memory_lookup_calls;
enum kernel_memory_object_status __real_kernel_memory_object_find_page(struct kernel_memory_object *,
    uint64_t,uint64_t *);
enum kernel_memory_object_status __wrap_kernel_memory_object_find_page(struct kernel_memory_object *object,
    uint64_t index,uint64_t *page)
{
    if (watch_memory_staging) memory_lookup_calls++;
    return __real_kernel_memory_object_find_page(object,index,page);
}
static uint64_t direct_read_target;
static unsigned direct_read_pin_seen;
static unsigned watch_write_source, write_source_pins;
static struct kernel_vfs_node *watch_sparse_node;
static size_t sparse_spans,sparse_source_bytes;
static struct kernel_vfs_node *fail_range_node;
static unsigned fail_range_writeback;
static unsigned mapped_range_inode, mapped_range_entered, mapped_range_continue, mapped_range_batches;
int __real_ext4_fpwrite_mapped_batch(ext4_file *, struct file_write_span *, unsigned);
int __wrap_ext4_fpwrite_mapped_batch(ext4_file *file, struct file_write_span *spans, unsigned count)
{
    if (file->inode == __atomic_load_n(&mapped_range_inode, __ATOMIC_ACQUIRE)) {
        if (!spans[0].offset) {
            assert(count == 1);
            __atomic_store_n(&mapped_range_entered, 1, __ATOMIC_RELEASE);
            while (!__atomic_load_n(&mapped_range_continue, __ATOMIC_ACQUIRE)) sched_yield();
        } else {
            assert(count == 3);
            for (unsigned i = 0; i < count; i++)
                assert(spans[i].offset == (2U + 2U*i)*BOAROS_PAGE_SIZE &&
                    spans[i].size == BOAROS_PAGE_SIZE);
            __atomic_add_fetch(&mapped_range_batches, 1, __ATOMIC_RELAXED);
        }
    }
    return __real_ext4_fpwrite_mapped_batch(file, spans, count);
}
int __real_kernel_vfs_node_writeback(struct kernel_vfs_node *,struct file_write_span *,size_t, struct file_writeback_wait *);
int __wrap_kernel_vfs_node_writeback(struct kernel_vfs_node *node,struct file_write_span *spans,size_t count, struct file_writeback_wait *wait)
{
    if (node == __atomic_load_n(&fail_range_node, __ATOMIC_ACQUIRE) &&
        __atomic_exchange_n(&fail_range_writeback, 0, __ATOMIC_ACQ_REL)) {
        kernel_vfs_record_writeback_error(node, -KERNEL_EIO);
        return -KERNEL_EIO;
    }
    if (node==watch_sparse_node) {
        sparse_spans+=count;
        for (size_t i=0;i<count;i++) sparse_source_bytes+=spans[i].source_size;
    }
    return __real_kernel_vfs_node_writeback(node,spans,count,wait);
}
static unsigned direct_inode_held,direct_inode_release;
enum kernel_uaccess_status __real_kernel_uaccess_pin_user_page(struct kernel_mm *,uint64_t,uint32_t,struct kernel_mm_user_pin *);
enum kernel_uaccess_status __wrap_kernel_uaccess_pin_user_page(struct kernel_mm *space,uint64_t address,uint32_t access,struct kernel_mm_user_pin *pin)
{
    enum kernel_uaccess_status status=__real_kernel_uaccess_pin_user_page(space,address,access,pin);
    if (watch_write_source && !status && access==KERNEL_MM_READ &&
        (address&~BOAROS_PAGE_MASK)==0x100000) write_source_pins++;
    if (!status && direct_read_target==address && kernel_cpu_current()->logical_id==1)
        __atomic_store_n(&direct_read_pin_seen,1,__ATOMIC_RELEASE);
    return status;
}
enum kernel_task_status __real_kernel_task_io_buffer_acquire(struct kernel_task_io_buffer *,struct physical_page_allocator *);
enum kernel_task_status __wrap_kernel_task_io_buffer_acquire(struct kernel_task_io_buffer *buffer,struct physical_page_allocator *allocator)
{
    if (watch_memory_staging) memory_staging_calls++;
    if (directory_scratch_fail) return KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE;
    return __real_kernel_task_io_buffer_acquire(buffer,allocator);
}
#if !defined(TCP_IO_CASES) && !defined(LOOP_IO_CASES) && !defined(FALLOCATE_SYNC_CASES)
enum kernel_time_status __wrap_kernel_time_deadline_from_monotonic(uint64_t target,uint64_t *deadline)
{
    *deadline=target;
    return target<=kernel_time_monotonic_ns()?KERNEL_TIME_STATUS_DEADLINE_PASSED:KERNEL_TIME_STATUS_OK;
}
#endif
#ifdef LOOP_IO_CASES
static unsigned char arena[64*1024*1024] __attribute__((aligned(16384)));
#else
static unsigned char arena[32*1024*1024] __attribute__((aligned(16384)));
#endif
static unsigned char backend[16*1024*1024] __attribute__((aligned(16384)));
static void *access_page(uint64_t address) { return (void *)(uintptr_t)address; }
static int page_address(const void *page,uint64_t *address) { *address=(uintptr_t)page; return 1; }
static struct kernel_mm mm;
static struct kernel_files files;
static struct kernel_fs_context fs;
static struct kernel_open_file_description *control;
static int image;
static unsigned fail_memlock_read,memlock_reads;
static uint64_t context;
static uint64_t shared_mapping;
static struct kernel_files views[4];
static struct kernel_open_file_description *controls[4];
static unsigned pause_access,access_entered,resume_access,stop_done;
static unsigned pause_local_access,local_access_entered,resume_local_access;
#define PACKETS 32U
struct packet { uint32_t actor,sequence; unsigned char payload[24]; };
static pthread_barrier_t launch;
#define FUTEX_ADDRESS UINT64_C(0x600000)
static _Thread_local unsigned futex_role;
static _Thread_local unsigned completed_buffer_wait;
static unsigned futex_registered,futex_edit_ready,futex_word_read;
#ifdef TCP_IO_CASES
static void tcp_wait_preparing(struct kernel_wait_queue *);
static void tcp_wait_prepared(struct kernel_wait_queue *,uint64_t);
static void tcp_wait_parking(const struct kernel_wait_token *);
static void tcp_wait_finishing(const struct kernel_wait_token *);
static void tcp_wait_finished(void);
static void tcp_wait_locking(struct kernel_rwlock *);
static int tcp_batch_unpinning(struct kernel_mm_user_pin *);
static void tcp_batch_unpinned(struct kernel_mm_user_pin *);
#endif
static struct kernel_wait_queue *directory_offset_queue;
static unsigned directory_offset_waiting;
static struct kernel_wait_queue *vmsplice_wait_queue;
static unsigned vmsplice_wait_registered;
enum kernel_scheduler_status __real_kernel_wait_prepare_node_locked(struct kernel_wait_queue *,
    struct kernel_wait_node *,int,struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_prepare_node_locked(struct kernel_wait_queue *queue,
    struct kernel_wait_node *node,int interruptible,struct kernel_wait_token *token)
{
    enum kernel_scheduler_status status=__real_kernel_wait_prepare_node_locked(queue,node,interruptible,token);
    if (!status && interruptible && futex_role==1)
        __atomic_store_n(&futex_registered,1,__ATOMIC_RELEASE);
    return status;
}
enum kernel_scheduler_status __real_kernel_wait_prepare(struct kernel_wait_queue *,uint64_t,int,struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_prepare(struct kernel_wait_queue *queue,
    uint64_t deadline,int interruptible,struct kernel_wait_token *token)
{
    assert(!completed_buffer_wait && "completed ext4 load registered an unconditional wait");
#ifdef TCP_IO_CASES
    tcp_wait_preparing(queue);
#endif
    enum kernel_scheduler_status status=__real_kernel_wait_prepare(queue,deadline,interruptible,token);
    if (!status && queue==directory_offset_queue) __atomic_store_n(&directory_offset_waiting,1,__ATOMIC_RELEASE);
    if (!status && queue==vmsplice_wait_queue)__atomic_store_n(&vmsplice_wait_registered,1,__ATOMIC_RELEASE);
#ifdef TCP_IO_CASES
    if (!status) tcp_wait_prepared(queue,deadline);
#endif
    if (!status && futex_role==2) {
        __atomic_store_n(&futex_edit_ready,1,__ATOMIC_RELEASE);
    }
    return status;
}
#ifdef TCP_IO_CASES
enum kernel_scheduler_status __real_kernel_wait_prepare_poll(struct kernel_wait_queue *,
    uint64_t, uint32_t, struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_prepare_poll(struct kernel_wait_queue *queue,
    uint64_t deadline, uint32_t mask, struct kernel_wait_token *token)
{
    tcp_wait_preparing(queue);
    enum kernel_scheduler_status status=__real_kernel_wait_prepare_poll(queue,deadline,mask,token);
    if (!status) tcp_wait_prepared(queue,deadline);
    return status;
}
enum kernel_scheduler_status __real_kernel_wait_park_and_finish(struct kernel_wait_token *,
    enum kernel_wait_wake_reason *);
enum kernel_scheduler_status __wrap_kernel_wait_park_and_finish(struct kernel_wait_token *token,
    enum kernel_wait_wake_reason *reason)
{
    tcp_wait_parking(token);
    struct kernel_wait_token observed=*token;
    enum kernel_scheduler_status status=__real_kernel_wait_park_and_finish(token,reason);
    if (!status) {
        tcp_wait_finishing(&observed);
        tcp_wait_finished();
    }
    return status;
}
enum kernel_scheduler_status __real_kernel_wait_park(const struct kernel_wait_token *,enum kernel_wait_wake_reason *);
enum kernel_scheduler_status __wrap_kernel_wait_park(const struct kernel_wait_token *token,
    enum kernel_wait_wake_reason *reason)
{
    tcp_wait_parking(token);
    return __real_kernel_wait_park(token,reason);
}
enum kernel_scheduler_status __real_kernel_wait_finish(struct kernel_wait_token *);
enum kernel_scheduler_status __wrap_kernel_wait_finish(struct kernel_wait_token *token)
{
    tcp_wait_finishing(token);
    enum kernel_scheduler_status status=__real_kernel_wait_finish(token);
    if (!status) tcp_wait_finished();
    return status;
}
#endif
static unsigned path_expansion_observed,path_expansion_failed,path_expansion_allocations;
static unsigned path_snapshot_watch,path_snapshot_allocations;
static size_t iov_allocation_size;
static unsigned iov_allocations,iov_allocation_failure;
enum kernel_heap_status __real_kernel_heap_allocate(struct kernel_heap *,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_allocate(struct kernel_heap *heap,size_t size,void **owner)
{
    if (path_snapshot_watch && size==KERNEL_FS_PATH_MAX) path_snapshot_allocations++;
    if (iov_allocation_size && size==iov_allocation_size) {
        iov_allocations++;
        if (iov_allocation_failure) return KERNEL_HEAP_STATUS_EMPTY;
    }
    if (path_expansion_observed && size==2U*KERNEL_FS_PATH_MAX) {
        path_expansion_allocations++;
        if (path_expansion_failed) return KERNEL_HEAP_STATUS_EMPTY;
    }
    return __real_kernel_heap_allocate(heap,size,owner);
}
static struct kernel_rwlock *namespace_observed_lock;
static unsigned namespace_lock_acquisitions;
static const struct kernel_rwlock *advice_closing_lock;
static unsigned advice_close_waiting;
static _Thread_local const struct kernel_rwlock *write_sequence_lock;
static _Thread_local unsigned write_sequence_queries,write_sequence_acquisitions;
int __real_kernel_lock_held(const struct kernel_rwlock *,int);
int __wrap_kernel_lock_held(const struct kernel_rwlock *lock,int write)
{
    if (lock==write_sequence_lock) write_sequence_queries++;
    return __real_kernel_lock_held(lock,write);
}
void __real_kernel_rwlock_write(struct kernel_rwlock *,struct kernel_lock_guard *);
void __wrap_kernel_rwlock_write(struct kernel_rwlock *lock,struct kernel_lock_guard *guard)
{
    if (lock==namespace_observed_lock) namespace_lock_acquisitions++;
    if (lock==advice_closing_lock) __atomic_store_n(&advice_close_waiting,1,__ATOMIC_RELEASE);
    if (lock==write_sequence_lock) write_sequence_acquisitions++;
#ifdef TCP_IO_CASES
    tcp_wait_locking(lock);
#endif
    __real_kernel_rwlock_write(lock,guard);
}
void __real_riscv_smp_sync_user(uint32_t,uint64_t,uint64_t,int);
void __wrap_riscv_smp_sync_user(uint32_t targets,uint64_t address,uint64_t size,int instructions)
{
    __real_riscv_smp_sync_user(targets,address,size,instructions);
    if (futex_role==2) {
        assert(!kernel_cpu_current()->raw_locks);
        __atomic_store_n(&futex_edit_ready,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&futex_word_read,__ATOMIC_ACQUIRE)) sched_yield();
    }
}
void __real_kernel_mm_unpin_user_page(struct kernel_mm_user_pin *);
void __wrap_kernel_mm_unpin_user_page(struct kernel_mm_user_pin *pin)
{
#ifdef TCP_IO_CASES
    int batch=tcp_batch_unpinning(pin);
#endif
    __real_kernel_mm_unpin_user_page(pin);
#ifdef TCP_IO_CASES
    if(batch) tcp_batch_unpinned(pin);
#endif
}
enum kernel_mm_status __real_kernel_mm_try_futex_read(const struct kernel_mm *,uint64_t,uint32_t *);
enum kernel_mm_status __wrap_kernel_mm_try_futex_read(const struct kernel_mm *mm,uint64_t address,uint32_t *value)
{
    enum kernel_mm_status status=__real_kernel_mm_try_futex_read(mm,address,value);
    if (futex_role==1 && status==KERNEL_MM_STATUS_OK) {
        assert(*value==1 && !kernel_cpu_current()->raw_locks && !kernel_io_context_current()->user_pins);
        /* 已读完比较值而尚未登记；桶资格阻止另一任务的WAKE越过登记。
         * 期间实际撤销写许可，检查PTE变更无需依赖已无用途的物理pin。 */
        __atomic_store_n(&futex_word_read,1,__ATOMIC_RELEASE);
        while(!__atomic_load_n(&futex_edit_ready,__ATOMIC_ACQUIRE))sched_yield();
    }
    return status;
}
static void *futex_waiter(void *unused)
{
    (void)unused;mm_test_attach(1);mm_test_bind(&mm);mm_test_context=context;
    kernel_cpu_current()->logical_id=0;futex_role=1;
    uintptr_t irq=arch_interrupt_save();enum kernel_scheduler_status status;
    assert(!kernel_futex(kernel_task_current(),FUTEX_ADDRESS,128,1,0,0,0,&status) && !status);
    arch_interrupt_restore(irq);
    assert(!kernel_task_current()->futex_request && kernel_wait_record_phase(&kernel_task_current()->wait)==KERNEL_WAIT_FINISHED);
    mm_test_finish();return NULL;
}
static void *futex_editor(void *unused)
{
    (void)unused;mm_test_attach(2);mm_test_bind(&mm);mm_test_context=context;
    kernel_cpu_current()->logical_id=1;futex_role=2;
    while (!__atomic_load_n(&futex_word_read,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!kernel_mm_mprotect(&mm,FUTEX_ADDRESS,BOAROS_PAGE_SIZE,KERNEL_MM_READ));
    futex_role=0;
    uintptr_t irq=arch_interrupt_save();enum kernel_scheduler_status status;
    assert(kernel_futex(kernel_task_current(),FUTEX_ADDRESS,129,1,0,0,0,&status)==1 && !status);
    arch_interrupt_restore(irq);
    mm_test_finish();return NULL;
}
static void futex_pin_case(void)
{
    uint64_t address;uint32_t word=1;size_t copied;
    assert(!kernel_mm_mmap_anonymous(&mm,FUTEX_ADDRESS,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED_NOREPLACE,&address) && address==FUTEX_ADDRESS);
    assert(!kernel_copy_to_user(&mm,address,&word,sizeof(word),&copied) && copied==sizeof(word));
    futex_registered=futex_edit_ready=futex_word_read=0;
    pthread_t waiter,editor;
    assert(!pthread_create(&editor,NULL,futex_editor,NULL) && !pthread_create(&waiter,NULL,futex_waiter,NULL));
    assert(!pthread_join(waiter,NULL) && !pthread_join(editor,NULL));
    assert(futex_registered && futex_word_read && futex_edit_ready);
    assert(!kernel_mm_munmap(&mm,address,BOAROS_PAGE_SIZE));
    struct kernel_mm_concurrency_state state;kernel_mm_get_concurrency_state(&mm,&state);
    assert(!state.pins && !state.write_pins && !state.pending_retirement);
    puts("PASS private futex comparison vs actual mprotect: bucket preserves registration/wake order without a page pin, final owners returned");
}
unsigned mm_test_parked(unsigned);
enum robust_futex_mode { ROBUST_FUTEX_OWNER_DIED, ROBUST_FUTEX_PENDING_UNLOCK,
                         ROBUST_FUTEX_BEFORE_WAIT };
struct robust_futex_user {
    uint64_t next;
    int64_t offset;
    uint64_t pending,entry_next;
    uint32_t word;
};
struct robust_futex_case {
    enum robust_futex_mode mode;
    int32_t owner_tid;
    unsigned park_before,cleaned;
};
#define ROBUST_FUTEX_WORD (FUTEX_ADDRESS+offsetof(struct robust_futex_user,word))
static void robust_futex_owners_returned(void)
{
    struct kernel_task *task=kernel_task_current();
    struct kernel_wait_node *node=&task->default_wait_node;
    assert(!task->robust_list_head && !task->futex_request);
    /* wait_finish清除token绑定；record.generation自身仍保留历史代号。 */
    assert(kernel_wait_record_phase(&task->wait)==KERNEL_WAIT_FINISHED && task->wait.on_cpu &&
        !task->wait.nodes && !task->wait.borrows && !task->wait.deadline &&
        !task->wait.interruptible && !task->wait.ready_pending &&
        !node->generation && !node->token_next && !node->queue &&
        !node->borrow_owner && !node->references);
    assert(!kernel_io_context_current()->user_pins && !kernel_cpu_current()->raw_locks);
}
static void *robust_futex_waiter(void *opaque)
{
    struct robust_futex_case *test=opaque;
    mm_test_attach(1);mm_test_bind(&mm);mm_test_context=context;
    struct kernel_task *task=kernel_task_current();task->tid=test->owner_tid+1;
    if(test->mode==ROBUST_FUTEX_BEFORE_WAIT)
        while(!__atomic_load_n(&test->cleaned,__ATOMIC_ACQUIRE))sched_yield();
    uint32_t expected=test->mode==ROBUST_FUTEX_PENDING_UNLOCK?0:
        (uint32_t)test->owner_tid|UINT32_C(0x80000000);
    uintptr_t irq=arch_interrupt_save();enum kernel_scheduler_status status;
    int64_t result=kernel_futex(task,ROBUST_FUTEX_WORD,0,expected,0,0,0,&status);
    assert(status==KERNEL_SCHEDULER_STATUS_OK &&
        result==(test->mode==ROBUST_FUTEX_BEFORE_WAIT?-KERNEL_EAGAIN:0));
    arch_interrupt_restore(irq);
    assert(mm_test_parked(1)==test->park_before+(test->mode!=ROBUST_FUTEX_BEFORE_WAIT));
    assert((kernel_wait_record_generation(&task->wait)!=0)==(test->mode!=ROBUST_FUTEX_BEFORE_WAIT));
    robust_futex_owners_returned();mm_test_finish();return NULL;
}
static void *robust_futex_owner(void *opaque)
{
    struct robust_futex_case *test=opaque;
    mm_test_attach(2);mm_test_bind(&mm);mm_test_context=context;
    struct kernel_task *task=kernel_task_current();task->tid=test->owner_tid;
    kernel_futex_set_robust_list(task,FUTEX_ADDRESS);
    assert(kernel_futex_get_robust_list(task)==FUTEX_ADDRESS);
    if(test->mode!=ROBUST_FUTEX_BEFORE_WAIT) {
        /* 只在真实wait_park提交后清理；用户ready或等待时长不能证明已登记。 */
        while(mm_test_parked(1)==test->park_before)sched_yield();
        assert(mm_test_parked(1)==test->park_before+1);
    }
    uintptr_t irq=arch_interrupt_save();
    assert(task->tid==test->owner_tid);
    kernel_futex_release_robust(task,task->tid);
    assert(!kernel_futex_get_robust_list(task));
    arch_interrupt_restore(irq);
    robust_futex_owners_returned();
    __atomic_store_n(&test->cleaned,1,__ATOMIC_RELEASE);
    mm_test_finish();return NULL;
}
static void futex_robust_cases(void)
{
    uint64_t pages_before=physical_page_available(mm.allocator),address;
    struct kernel_mm_concurrency_state before,after;
    kernel_mm_get_concurrency_state(&mm,&before);
    assert(!before.pins && !before.write_pins && !before.pending_retirement);
    /* 前例已munmap；重新取得RW映射，不继承其mprotect留下的只读许可。 */
    assert(!kernel_mm_mmap_anonymous(&mm,FUTEX_ADDRESS,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED_NOREPLACE,&address) && address==FUTEX_ADDRESS);
    for(enum robust_futex_mode mode=ROBUST_FUTEX_OWNER_DIED;mode<=ROBUST_FUTEX_BEFORE_WAIT;mode++) {
        struct robust_futex_case test={.mode=mode,.owner_tid=1234+mode,.park_before=mm_test_parked(1)};
        uint64_t entry=FUTEX_ADDRESS+offsetof(struct robust_futex_user,entry_next);
        struct robust_futex_user user={.next=mode==ROBUST_FUTEX_PENDING_UNLOCK?FUTEX_ADDRESS:entry,
            .offset=offsetof(struct robust_futex_user,word)-offsetof(struct robust_futex_user,entry_next),
            .pending=mode==ROBUST_FUTEX_PENDING_UNLOCK?entry:0,.entry_next=FUTEX_ADDRESS,
            .word=mode==ROBUST_FUTEX_PENDING_UNLOCK?0:(uint32_t)test.owner_tid|UINT32_C(0x80000000)};
        size_t copied;
        assert(!kernel_copy_to_user(&mm,address,&user,sizeof(user),&copied) && copied==sizeof(user));
        uint64_t resident_pages=physical_page_available(mm.allocator);
        pthread_t waiter,owner;
        assert(!pthread_create(&owner,NULL,robust_futex_owner,&test) &&
            !pthread_create(&waiter,NULL,robust_futex_waiter,&test));
        assert(!pthread_join(waiter,NULL) && !pthread_join(owner,NULL));
        assert(__atomic_load_n(&test.cleaned,__ATOMIC_ACQUIRE));
        assert(!kernel_copy_from_user(&mm,&user,address,sizeof(user),&copied) && copied==sizeof(user));
        assert(user.word==(mode==ROBUST_FUTEX_PENDING_UNLOCK?0:UINT32_C(0xc0000000)));
        kernel_mm_get_concurrency_state(&mm,&after);
        assert(!after.pins && !after.write_pins && !after.pending_retirement &&
            after.references==before.references && after.users==before.users &&
            physical_page_available(mm.allocator)==resident_pages);
    }
    assert(!kernel_mm_munmap(&mm,address,BOAROS_PAGE_SIZE));
    kernel_mm_get_concurrency_state(&mm,&after);
    assert(!after.pins && !after.write_pins && !after.pending_retirement &&
        after.references==before.references && after.users==before.users &&
        physical_page_available(mm.allocator)==pages_before);
    puts("PASS robust futex cleanup: committed owner-death/pending-unlock wakes, early EAGAIN, wait/pin/page owners returned");
}
static unsigned lock_set_entered,lock_close_done;
static _Thread_local int pause_lock_set;
int __real_kernel_record_lock_set(struct kernel_record_lock_state *,struct kernel_record_lock **,
    const void *,uint8_t,int32_t,int64_t,int64_t,int16_t,struct kernel_heap *,struct kernel_raw_rwlock *);
int __wrap_kernel_record_lock_set(struct kernel_record_lock_state *state,struct kernel_record_lock **head,
    const void *owner,uint8_t kind,int32_t pid,int64_t first,int64_t last,int16_t type,struct kernel_heap *heap,
    struct kernel_raw_rwlock *owner_lock)
{
    if (pause_lock_set) {
        pause_lock_set=0;
        __atomic_store_n(&lock_set_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&lock_close_done,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return __real_kernel_record_lock_set(state,head,owner,kind,pid,first,last,type,heap,owner_lock);
}
static void *close_before_lock_publish(void *unused)
{
    (void)unused;mm_test_attach(1);mm_test_bind(&mm);mm_test_bind_files(&files);mm_test_context=context;
    while (!__atomic_load_n(&lock_set_entered,__ATOMIC_ACQUIRE)) sched_yield();
    int64_t result;
    assert(!kernel_files_close(&files,0,&result) && !result);
    __atomic_store_n(&lock_close_done,1,__ATOMIC_RELEASE);
    mm_test_finish();return NULL;
}
static void close_lock_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    mm_test_attach(0);mm_test_activate_task();mm_test_bind(&mm);mm_test_bind_files(&files);mm_test_context=context;
    files=(struct kernel_files){0};assert(!kernel_files_create(&files,heap));
    int error;
    assert(!kernel_open_file_create_mode(heap,mount,"/close-before-first-lock",0600,&control,&error) && !error);
    control->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&control->file));
    struct kernel_open_file_description *slot=control;
    assert(!kernel_open_file_acquire(slot) && !kernel_files_install_new_owned_at(&files,0,0,&slot));
    struct { int16_t type,whence; int32_t pad; int64_t start,length; int32_t pid,reserved; } flock={.type=1,.length=1};
    size_t copied;
    assert(!kernel_copy_to_user(&mm,0x200000,&flock,sizeof(flock),&copied) && copied==sizeof(flock));
    struct kernel_task *task=kernel_task_current();
    task->arch.user_mode=1;task->tid=1;task->tid_owned=1;task->group_leader=task;task->group_members=1;
    lock_set_entered=lock_close_done=0;pause_lock_set=1;
    pthread_t closer;assert(!pthread_create(&closer,NULL,close_before_lock_publish,NULL));
    int64_t result;
    assert(!kernel_files_fcntl_lock(&files,&mm,task,0,KERNEL_FILES_F_SETLK,0x200000,&result) && result==-KERNEL_EBADF);
    assert(!pthread_join(closer,NULL));
    task->arch.user_mode=0;
    assert(!files.record->record_locks && !kernel_vfs_node_record_locks(kernel_open_file_node(control))->root);
    mm_test_bind(NULL);mm_test_bind_files(NULL);
    assert(!kernel_files_release(&files) && !kernel_open_file_release(&control));
    puts("PASS first POSIX lock races actual close before publication: EBADF, no inode lock or owner left");
}
static void local_lock_close_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache)
{
    struct kernel_open_file_description *locked=NULL,*observer=NULL;
    int error;
    assert(!kernel_open_file_create_mode(heap,mount,"/worker-lock-close",0600,&locked,&error) && !error);
    assert(!kernel_open_file_create(heap,mount,"/worker-lock-close",&observer,&error) && !error);
    struct kernel_record_lock_state *state=kernel_vfs_node_record_locks(kernel_open_file_node(observer));
    {
        KERNEL_IRQ_SCOPE(irq);
        assert(!kernel_record_lock_set(state,&locked->record_locks,locked,1,1,0,7,1,heap,NULL));
    }
    assert(state->root && arch_interrupt_is_enabled());
    assert(!kernel_page_cache_start_worker(cache));
    mm_test_attach(0);mm_test_activate_task();mm_test_bind(&mm);mm_test_context=context;
    kernel_cpu_current()->logical_id=1;
    struct kernel_page_cache_concurrency_state before,after;
    kernel_page_cache_get_concurrency_state(cache,&before);
    assert(!kernel_open_file_release(&locked) && !locked && arch_interrupt_is_enabled());
    kernel_page_cache_get_concurrency_state(cache,&after);
    assert(after.executions_completed==before.executions_completed && !state->root);
    assert(!kernel_open_file_release(&observer) && !observer);
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
    kernel_page_cache_stop_worker(cache);
    puts("PASS final OFD lock release on the calling CPU with worker online: IRQ restored, inode owners returned");
}
static unsigned read_seen[4][PACKETS];
static void *parallel_reader(void *argument)
{
    unsigned id=(unsigned)(uintptr_t)argument;
    mm_test_attach(id+1);kernel_cpu_current()->logical_id=id&1;
    mm_test_bind(&mm);mm_test_bind_files(&views[id]);mm_test_context=context;
    int started=pthread_barrier_wait(&launch);
    assert(!started || started==PTHREAD_BARRIER_SERIAL_THREAD);
    uint64_t buffer=0x200000+id*BOAROS_PAGE_SIZE;
    for(unsigned n=0;n<PACKETS;n++) {
        int64_t result;size_t copied;
        if(n&1) {
            struct kernel_uaccess_iovec iov[2]={{buffer,13},{buffer+13,sizeof(struct packet)-13}};
            assert(!kernel_copy_to_user(&mm,buffer+128,iov,sizeof(iov),&copied) && copied==sizeof(iov));
            assert(!kernel_files_readv(&views[id],&mm,0,buffer+128,2,&result));
        } else assert(!kernel_files_read(&views[id],&mm,0,buffer,sizeof(struct packet),&result));
        struct packet packet;
        assert(result==sizeof(packet) && !kernel_copy_from_user(&mm,&packet,buffer,sizeof(packet),&copied) && copied==sizeof(packet));
        assert(packet.actor<4 && packet.sequence<PACKETS && !__atomic_fetch_add(&read_seen[packet.actor][packet.sequence],1,__ATOMIC_RELAXED));
        for(unsigned j=0;j<sizeof(packet.payload);j++)assert(packet.payload[j]==0x40+packet.actor);
    }
    assert(!kernel_files_release(&views[id]));mm_test_finish();return 0;
}
static void *parallel_writer(void *argument)
{
    unsigned id=(unsigned)(uintptr_t)argument;
    mm_test_attach(id+1); kernel_cpu_current()->logical_id=id&1;
    mm_test_bind(&mm); mm_test_bind_files(&views[id]); mm_test_context=context;
    int started=pthread_barrier_wait(&launch);
    assert(!started || started==PTHREAD_BARRIER_SERIAL_THREAD);
    for (unsigned sequence=0;sequence<PACKETS;sequence++) {
        struct packet packet={.actor=id,.sequence=sequence};
        memset(packet.payload,(int)(0x40+id),sizeof(packet.payload));
        size_t copied; int64_t result;
        assert(!kernel_copy_to_user(&mm,0x200000+id*BOAROS_PAGE_SIZE,&packet,sizeof(packet),&copied) && copied==sizeof(packet));
        assert(!kernel_files_write(&views[id],&mm,id,0x200000+id*BOAROS_PAGE_SIZE,sizeof(packet),&result) && result==sizeof(packet));
    }
    assert(!kernel_files_release(&views[id])); mm_test_finish(); return 0;
}
static void parallel_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache,unsigned actors,int append)
{
    char name[32]; snprintf(name,sizeof(name),"/parallel-%u-%d",actors,append);
    files=(struct kernel_files){0}; assert(!kernel_files_create(&files,heap));
    int error; int64_t result;
    for (unsigned i=0;i<actors;i++) {
        if (!i) assert(!kernel_open_file_create_mode(heap,mount,name,0600,&controls[i],&error) && !error);
        else if (append) assert(!kernel_open_file_create(heap,mount,name,&controls[i],&error) && !error);
        else { controls[i]=controls[0]; assert(!kernel_open_file_acquire(controls[i])); }
        controls[i]->open_flags=2|(append?KERNEL_FILES_O_APPEND:0);
        if (append || !i) assert(!kernel_vfs_file_acquire_write(&controls[i]->file));
        struct kernel_open_file_description *slot=controls[i];
        assert(!kernel_open_file_acquire(slot) && !kernel_files_install_new_owned_at(&files,i,0,&slot));
    }
    if (cache) assert(!kernel_page_cache_start_worker(cache));
    assert(!kernel_files_check_task_domain(&files,&mm));
    assert(!pthread_barrier_init(&launch,0,actors)); pthread_t threads[4];
    for (unsigned i=0;i<actors;i++) {
        views[i]=(struct kernel_files){0}; assert(!kernel_files_acquire(&views[i],&files));
        assert(!pthread_create(&threads[i],0,parallel_writer,(void *)(uintptr_t)i));
    }
    for (unsigned i=0;i<actors;i++) assert(!pthread_join(threads[i],0));
    assert(!pthread_barrier_destroy(&launch)); mm_test_attach(0); mm_test_activate_task();
    assert(!kernel_files_lseek(&files,0,0,1,&result));
    int64_t total=(int64_t)(actors*PACKETS*sizeof(struct packet));
    if (append) assert(result>=(int64_t)(PACKETS*sizeof(struct packet)) && result<=total &&
        result%(int64_t)sizeof(struct packet)==0);
    else assert(result==total);
    struct packet packets[4*PACKETS]; size_t done;
    assert(!kernel_open_file_pread(controls[0],0,packets,actors*PACKETS*sizeof(*packets),&done) &&
        done==actors*PACKETS*sizeof(*packets));
    if (append) assert(packets[result/sizeof(struct packet)-1].actor==0 &&
        packets[result/sizeof(struct packet)-1].sequence==PACKETS-1);
    unsigned seen[4][PACKETS]={0};
    for (unsigned i=0;i<actors*PACKETS;i++) {
        assert(packets[i].actor<actors && packets[i].sequence<PACKETS &&
            !seen[packets[i].actor][packets[i].sequence]++);
        for (unsigned j=0;j<sizeof(packets[i].payload);j++)
            assert(packets[i].payload[j]==0x40+packets[i].actor);
    }
    if(!append) {
        assert(!kernel_files_lseek(&files,0,0,0,&result) && !result);
        struct kernel_page_cache_concurrency_state before={0},after={0};
        if(cache)kernel_page_cache_get_concurrency_state(cache,&before);
        memset(read_seen,0,sizeof(read_seen));
        assert(!pthread_barrier_init(&launch,0,actors));
        for(unsigned i=0;i<actors;i++) {
            views[i]=(struct kernel_files){0};assert(!kernel_files_acquire(&views[i],&files));
            assert(!pthread_create(&threads[i],0,parallel_reader,(void *)(uintptr_t)i));
        }
        for(unsigned i=0;i<actors;i++)assert(!pthread_join(threads[i],0));
        assert(!pthread_barrier_destroy(&launch));mm_test_attach(0);mm_test_activate_task();
        assert(controls[0]->offset==(uint64_t)total);
        for(unsigned i=0;i<actors;i++)for(unsigned n=0;n<PACKETS;n++)assert(read_seen[i][n]==1);
        if(cache) {
            kernel_page_cache_get_concurrency_state(cache,&after);
            assert(after.requests_queued==before.requests_queued);
        }
        puts("PASS shared OFD read/readv: unique complete packets, one total offset, hot hits stay off CPU0 queue");
    }
    assert(!kernel_files_sync(&files,0,0,&result) && !result);
    assert(!kernel_files_release(&files));
    for (unsigned i=0;i<actors;i++) assert(!kernel_open_file_release(&controls[i]));
    if (cache) kernel_page_cache_stop_worker(cache);
    printf("PASS %u threads %s %s: unique whole packets, offsets, final owners\n",actors,
        cache?"ext4":"tmpfs",append?"independent append OFDs":"shared OFD");
}
static enum kernel_block_status read_image(void *unused,uint64_t offset,void *data,size_t size)
{
    /* Namespace and file I/O submit on the initiating task's CPU. */
    (void)unused; assert(!kernel_cpu_current()->raw_locks);
    if (__atomic_exchange_n(&pause_access,0,__ATOMIC_ACQ_REL)) {
        __atomic_store_n(&access_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&resume_access,__ATOMIC_ACQUIRE)) sched_yield();
    }
    __atomic_fetch_add(&memlock_reads,1,__ATOMIC_RELAXED);
    if (fail_memlock_read) return KERNEL_BLOCK_STATUS_IO;
    return pread(image,data,size,offset)==(ssize_t)size?KERNEL_BLOCK_STATUS_OK:KERNEL_BLOCK_STATUS_IO;
}
static enum kernel_block_status write_image(void *unused,uint64_t offset,const void *data,size_t size)
{
    (void)unused; assert(!kernel_cpu_current()->raw_locks);
    return pwrite(image,data,size,offset)==(ssize_t)size?KERNEL_BLOCK_STATUS_OK:KERNEL_BLOCK_STATUS_IO;
}
static enum kernel_block_status flush_image(void *unused)
{ (void)unused; return fsync(image)?KERNEL_BLOCK_STATUS_IO:KERNEL_BLOCK_STATUS_OK; }
void __real_kernel_vfs_file_accessed(struct kernel_vfs_file *,uint32_t);
void __wrap_kernel_vfs_file_accessed(struct kernel_vfs_file *file,uint32_t flags)
{
    if(__atomic_exchange_n(&pause_local_access,0,__ATOMIC_ACQ_REL)) {
        __atomic_store_n(&local_access_entered,1,__ATOMIC_RELEASE);
        while(!__atomic_load_n(&resume_local_access,__ATOMIC_ACQUIRE))sched_yield();
    }
    __real_kernel_vfs_file_accessed(file,flags);
}
struct crossing { unsigned id,shared; enum kernel_files_status status; int64_t result; char bytes[8]; };
static void *crossing_read(void *argument)
{
    struct crossing *call=argument; mm_test_attach(call->id); mm_test_bind(&mm);
    mm_test_bind_files(&files); mm_test_context=context;
    uint64_t buffer=0x200000+call->id*BOAROS_PAGE_SIZE;
    call->status=call->shared ? kernel_files_read(&files,&mm,0,buffer,8,&call->result) :
        kernel_files_pread(&files,&mm,0,buffer,8,0,&call->result);
    if (!call->status && call->result>=0) {
        size_t copied;
        assert(call->result==8 && !kernel_copy_from_user(&mm,call->bytes,buffer,8,&copied) && copied==8);
    }
    mm_test_finish(); return 0;
}
static void *stop_requests(void *argument)
{
    mm_test_attach(0); mm_test_activate_task();
    kernel_page_cache_stop_worker(argument);
    __atomic_store_n(&stop_done,1,__ATOMIC_RELEASE); mm_test_finish(); return 0;
}
static void crossing_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache)
{
    int error; size_t done; int64_t result;
    files=(struct kernel_files){0}; assert(!kernel_files_create(&files,heap));
    for (unsigned i=0;i<2;i++) {
        assert(!kernel_open_file_create_mode(heap,mount,i?"/new-identity":"/old-identity",0600,&controls[i],&error) && !error);
        controls[i]->open_flags=2; assert(!kernel_vfs_file_acquire_write(&controls[i]->file));
        assert(!kernel_vfs_pwrite(&controls[i]->file,0,i?"replaced":"original",8,&done) && done==8);
        uint64_t observed=0;
        assert(!kernel_vfs_sync(&controls[i]->file,0,&observed) &&
            !kernel_page_cache_invalidate_node(cache,kernel_open_file_node(controls[i])));
        struct kernel_open_file_description *slot=controls[i];
        assert(!kernel_open_file_acquire(slot) && !kernel_files_install_new_owned_at(&files,i,0,&slot));
    }
    assert(!kernel_page_cache_start_worker(cache) && !kernel_files_check_task_domain(&files,&mm));
    access_entered=resume_access=stop_done=0; __atomic_store_n(&pause_access,1,__ATOMIC_RELEASE);
    struct crossing first={.id=1},queued={.id=2}; pthread_t active,pending,stopper;
    assert(!pthread_create(&active,0,crossing_read,&first));
    while (!__atomic_load_n(&access_entered,__ATOMIC_ACQUIRE)) sched_yield();
    /* The caller pins the original OFD; fd0 replacement cannot redirect it. */
    assert(!kernel_files_close(&files,0,&result) && !result && controls[0]->references==2);
    assert(!kernel_files_dup3(&files,1,0,0,&result) && result==0);
    assert(!pthread_create(&pending,0,crossing_read,&queued));
    /* Independent cold reads now share transfer qualification. The replacement
     * completes while the original OFD remains borrowed by the paused reader. */
    assert(!pthread_join(pending,0) && !queued.status && queued.result==8 && !memcmp(queued.bytes,"replaced",8));
    struct kernel_page_cache_concurrency_state state;
    kernel_page_cache_get_concurrency_state(cache,&state);
    assert(!state.running && !state.pending && !pthread_create(&stopper,0,stop_requests,cache));
    assert(!pthread_join(stopper,0) && __atomic_load_n(&stop_done,__ATOMIC_ACQUIRE));
    assert(controls[0]->references==2);
    __atomic_store_n(&resume_access,1,__ATOMIC_RELEASE);
    assert(!pthread_join(active,0) && !first.status && !memcmp(first.bytes,"original",8));
    kernel_page_cache_get_concurrency_state(cache,&state);
    assert(!state.pending && !state.running && !state.entry_borrows && state.executions_queued==state.executions_completed);
    mm_test_attach(0); mm_test_activate_task(); assert(!kernel_files_release(&files));
    for (unsigned i=0;i<2;i++) assert(!kernel_open_file_release(&controls[i]));
    puts("PASS caller OFD survives close/reuse and worker stop; physical I/O waiter reads replacement identity; final owners");
}
static void *crossing_seek(void *argument)
{
    struct crossing *call=argument;mm_test_attach(call->id);mm_test_bind(&mm);
    mm_test_bind_files(&files);mm_test_context=context;
    call->status=kernel_files_lseek(&files,0,0,1,&call->result);
    mm_test_finish();return 0;
}
static void borrowed_execution(void *argument)
{ (*(unsigned *)argument)++; }
static void *crossing_truncate(void *argument)
{
    struct crossing *call=argument;mm_test_attach(call->id);mm_test_bind(&mm);
    mm_test_bind_files(&files);mm_test_context=context;
    call->status=kernel_files_ftruncate(&files,0,8,&call->result);
    mm_test_finish();return NULL;
}
static void offset_handoff_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache)
{
    int error;size_t written;uint64_t observed=0;
    files=(struct kernel_files){0};assert(!kernel_files_create(&files,heap));
    assert(!kernel_open_file_create_mode(heap,mount,"/offset-handoff",0600,&control,&error) && !error);
    control->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&control->file) &&
        !kernel_vfs_pwrite(&control->file,0,"offset!!",8,&written) && written==8 &&
        !kernel_vfs_sync(&control->file,0,&observed) &&
        !kernel_page_cache_invalidate_node(cache,kernel_open_file_node(control)));
    struct kernel_open_file_description *slot=control;
    assert(!kernel_open_file_acquire(slot) && !kernel_files_install_new_owned_at(&files,0,0,&slot) &&
        !kernel_page_cache_start_worker(cache) && !kernel_files_check_task_domain(&files,&mm));
    {
        unsigned executed=0;
        struct kernel_mm_user_pin pin={0};
        assert(!kernel_mm_pin_user_page(&mm,0x200000,KERNEL_MM_READ,&pin));
        KERNEL_LOCK_SCOPE(offset);
        kernel_mutex_lock(&control->offset_lock,&offset);
        assert(kernel_open_file_sync_range(control,0,UINT64_MAX)==-KERNEL_EIO);
        assert(kernel_page_cache_run_cpu0_borrowing(cache,borrowed_execution,&executed,&offset)==KERNEL_PAGE_CACHE_STATUS_STATE && !executed);
        kernel_mm_unpin_user_page(&pin);
        struct kernel_lock_guard unregistered={.lock=&control->offset_lock.lock,.owner=kernel_io_context_current(),.write=1};
        assert(kernel_page_cache_run_cpu0_borrowing(cache,borrowed_execution,&executed,&unregistered)==KERNEL_PAGE_CACHE_STATUS_STATE && !executed);
        assert(!kernel_page_cache_run_cpu0_borrowing(cache,borrowed_execution,&executed,&offset) && executed==1 &&
            kernel_io_context_current()->locks==&offset && kernel_lock_held(&control->offset_lock.lock,1));
    }
    local_access_entered=resume_local_access=0;__atomic_store_n(&pause_local_access,1,__ATOMIC_RELEASE);
    struct crossing reader={.id=1,.shared=1},seeker={.id=2};pthread_t reading,seeking;
    assert(!pthread_create(&reading,0,crossing_read,&reader));
    while(!__atomic_load_n(&local_access_entered,__ATOMIC_ACQUIRE))sched_yield();
    struct kernel_page_cache_concurrency_state before,after;
    kernel_page_cache_get_concurrency_state(cache,&before);
    assert(!pthread_create(&seeking,0,crossing_seek,&seeker));
    for(;;) {
        unsigned waiting;
        { KERNEL_RAW_SCOPE(guard,&control->offset_lock.lock.metadata);waiting=control->offset_lock.lock.pending_head!=NULL; }
        if(waiting)break;
        sched_yield();
    }
    kernel_page_cache_get_concurrency_state(cache,&after);
    assert(after.executions_queued==before.executions_queued);
    __atomic_store_n(&resume_local_access,1,__ATOMIC_RELEASE);
    assert(!pthread_join(reading,0) && !pthread_join(seeking,0));
    assert(!reader.status && reader.result==8 && !memcmp(reader.bytes,"offset!!",8) &&
        !seeker.status && seeker.result==8 && control->offset==8);
    mm_test_attach(0);mm_test_activate_task();
    assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(control)));
    struct kernel_lock_guard writing={0};
    kernel_vfs_file_write_lock(&control->file,&writing);
    kernel_page_cache_get_concurrency_state(cache,&before);
    struct crossing truncating={.id=2},cold={.id=1};pthread_t truncater;
    assert(!pthread_create(&truncater,NULL,crossing_truncate,&truncating));
    struct kernel_vfs_node *node=kernel_open_file_node(control);
    for (;;) {
        unsigned waiting;
        { KERNEL_RAW_SCOPE(guard,&node->write_operation.lock.metadata);
          waiting=node->write_operation.lock.pending_head!=NULL; }
        if (waiting) break;
        sched_yield();
    }
    kernel_page_cache_get_concurrency_state(cache,&after);
    assert(after.executions_queued==before.executions_queued);
    assert(!pthread_create(&reading,NULL,crossing_read,&cold) && !pthread_join(reading,NULL));
    assert(!cold.status && cold.result==8 && !memcmp(cold.bytes,"offset!!",8));
    kernel_lock_release(&writing);
    assert(!pthread_join(truncater,NULL) && !truncating.status && !truncating.result);
    assert(!kernel_files_release(&files) && !kernel_open_file_release(&control));
    kernel_page_cache_stop_worker(cache);
    puts("PASS shared offset qualification precedes CPU0 queue: held read, waiting seek, cold miss and actual owners finish");
    puts("PASS truncate obtains write-operation qualification before queueing; blocked truncate cannot stop an active writer's cold read");
}
/* 独立同步不占文件位置或整次执行者；两个请求仍共享一个错误游标。 */
static unsigned sync_pause,sync_entered,sync_resume,sync_progress;
static struct kernel_vfs_file *write_sync_file;
static uint64_t write_sync_start,write_sync_end;
static int write_sync_data,write_sync_calls,write_sync_fail;
static struct kernel_open_file_description *write_sync_owner;
static uint32_t write_sync_expected_flags;
static void observe_write_sync(struct kernel_vfs_file *file,uint64_t start,uint64_t end,int data_only)
{
    if (file!=write_sync_file) return;
    if (write_sync_owner) assert(write_sync_owner->open_flags==write_sync_expected_flags);
    write_sync_start=start;write_sync_end=end;write_sync_data=data_only;write_sync_calls++;
    if (write_sync_fail) kernel_vfs_record_writeback_error(kernel_vfs_file_node(file),-KERNEL_EIO);
}
static void pause_sync_call(struct kernel_vfs_file *file)
{
    if (control && kernel_vfs_file_node(file)==kernel_open_file_node(control) &&
        __atomic_exchange_n(&sync_pause,0,__ATOMIC_ACQ_REL)) {
        assert(kernel_cpu_current()->logical_id==1 && !kernel_cpu_current()->raw_locks &&
            !kernel_io_context_current()->locks);
        __atomic_store_n(&sync_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&sync_resume,__ATOMIC_ACQUIRE)) sched_yield();
    }
}
int __real_kernel_vfs_sync_borrowing(struct kernel_vfs_file *,int,uint64_t *,const struct kernel_lock_guard *);
int __wrap_kernel_vfs_sync_borrowing(struct kernel_vfs_file *file,int data_only,uint64_t *observed,
    const struct kernel_lock_guard *borrowed)
{
    observe_write_sync(file,0,UINT64_MAX,data_only);
    pause_sync_call(file);
    return __real_kernel_vfs_sync_borrowing(file,data_only,observed,borrowed);
}
int __real_kernel_vfs_sync_range_borrowing(struct kernel_vfs_file *,uint64_t,uint64_t,int,
    uint64_t *,const struct kernel_lock_guard *);
int __wrap_kernel_vfs_sync_range_borrowing(struct kernel_vfs_file *file,uint64_t start,uint64_t end,
    int data_only,uint64_t *observed,const struct kernel_lock_guard *borrowed)
{
    observe_write_sync(file,start,end,data_only);
    return __real_kernel_vfs_sync_range_borrowing(file,start,end,data_only,observed,borrowed);
}
int __real_kernel_vfs_sync_range(struct kernel_vfs_file *,uint64_t,uint64_t,uint64_t *);
int __wrap_kernel_vfs_sync_range(struct kernel_vfs_file *file,uint64_t start,uint64_t end,uint64_t *observed)
{
    pause_sync_call(file);
    return __real_kernel_vfs_sync_range(file,start,end,observed);
}
static void *crossing_sync(void *argument)
{
    struct crossing *call=argument;mm_test_attach(call->id);mm_test_bind(&mm);
    mm_test_bind_files(&files);mm_test_context=context;
    kernel_cpu_current()->logical_id=1;
    if (call->shared) call->result=kernel_open_file_sync_range(control,0,UINT64_MAX);
    else call->status=kernel_files_sync(&files,0,0,&call->result);
    mm_test_finish();return NULL;
}
static void *sync_position_progress(void *argument)
{
    struct crossing *call=argument;mm_test_attach(call->id);mm_test_bind(&mm);
    mm_test_bind_files(&files);mm_test_context=context;
    kernel_cpu_current()->logical_id=1;
    uint64_t buffer=0x200000+call->id*BOAROS_PAGE_SIZE;size_t copied;
    call->status=kernel_files_read(&files,&mm,0,buffer,8,&call->result);
    assert(!call->status && call->result==8 &&
        !kernel_copy_from_user(&mm,call->bytes,buffer,8,&copied) && copied==8 &&
        !memcmp(call->bytes,"syncdata",8));
    call->status=kernel_files_lseek(&files,0,0,1,&call->result);
    assert(!call->status && call->result==8);
    __atomic_store_n(&sync_progress,1,__ATOMIC_RELEASE);
    mm_test_finish();return NULL;
}
static void synchronous_write_ranges(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};struct kernel_open_file_description *file=NULL;
    int error;int64_t result;size_t copied,written;
    assert(!kernel_files_create(&local,heap) &&
        !kernel_open_file_create_mode(heap,mount,"/sync-prefix",0600,&file,&error) && !error);
    assert(!kernel_vfs_file_acquire_write(&file->file));
    struct kernel_open_file_description *slot=file;
    assert(!kernel_files_install_new_owned_at(&local,0,0,&slot));
    uint64_t source=0x100000+2*BOAROS_PAGE_SIZE-4;
    assert(!kernel_copy_to_user(&mm,source,"sync",4,&copied) && copied==4);
    for (unsigned full=0;full<2;full++) for (unsigned append=0;append<2;append++)
    for (unsigned mode=0;mode<6;mode++) for (unsigned fault=0;fault<2;fault++) {
        file->open_flags=2;
        assert(!kernel_files_ftruncate(&local,0,0,&result) && !result &&
            !kernel_vfs_pwrite(&file->file,0,"seed!",5,&written) && written==5 &&
            !kernel_files_lseek(&local,0,2,0,&result) && result==2);
        uint32_t rwf=(full?KERNEL_RWF_SYNC:KERNEL_RWF_DSYNC)|
            (append?KERNEL_RWF_APPEND:KERNEL_RWF_NOAPPEND);
        file->open_flags=mode>=4?2|(append?0:KERNEL_FILES_O_APPEND):
            2|(full?KERNEL_FILES_O_SYNC:KERNEL_FILES_O_DSYNC)|(append?KERNEL_FILES_O_APPEND:0);
        write_sync_owner=file;write_sync_expected_flags=file->open_flags;
        struct kernel_uaccess_iovec iov[]={{source,4},{fault?source+4:source,4}};
        assert(!kernel_copy_to_user(&mm,0x200000,iov,sizeof(iov),&copied) && copied==sizeof(iov));
        write_sync_calls=0;write_sync_file=&file->file;
        write_sync_fail=full && append && (mode==3 || mode==5) && fault;
        enum kernel_files_status status=mode==0?kernel_files_write(&local,&mm,0,source,fault?8:4,&result):
            mode==1?kernel_files_pwrite(&local,&mm,0,source,fault?8:4,1,&result):
            mode==2?kernel_files_writev(&local,&mm,0,0x200000,2,&result):
            mode==3?kernel_files_pwritev(&local,&mm,0,0x200000,2,1,&result):
                    kernel_files_pwritev2(&local,&mm,0,0x200000,2,mode==4?-1:1,rwf,&result);
        write_sync_file=NULL;
        size_t start=append?5:(mode&1)?1:2;
        size_t count=fault || mode<2?4:8;
        assert(!status && result==(write_sync_fail?-KERNEL_EIO:(int64_t)count));
        if (write_sync_calls!=1 || write_sync_start!=start || write_sync_end!=start+count || write_sync_data!=(int)!full)
            fprintf(stderr,"FAIL sync accepted prefix: append=%u mode=%u fault=%u full=%u got=[%llu,%llu) data=%d\n",
                append,mode,fault,full,(unsigned long long)write_sync_start,
                (unsigned long long)write_sync_end,write_sync_data);
        assert(write_sync_calls==1 && write_sync_start==start && write_sync_end==start+count && write_sync_data==(int)!full);
        assert(file->offset==((mode&1)?2:start+count));
        unsigned char actual[8];
        assert(!kernel_open_file_pread(file,start,actual,count,&copied) && copied==count &&
            !memcmp(actual,count==8?"syncsync":"sync",count));
    }
    write_sync_fail=0;write_sync_owner=NULL;
    assert(!kernel_files_release(&local));
    puts("PASS sync accepted ranges: scalar/vector/v2, per-call flags stay private, EFAULT and failed sync preserve content/offset");
}
static void sync_offset_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache,int range_first)
{
    if (!range_first) synchronous_write_ranges(heap,mount);
    int error;size_t done;uint64_t observed=0;int64_t result;
    files=(struct kernel_files){0};assert(!kernel_files_create(&files,heap));
    assert(!kernel_open_file_create_mode(heap,mount,range_first?"/range-position":"/sync-position",0600,&control,&error) && !error);
    control->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&control->file) &&
        !kernel_vfs_pwrite(&control->file,0,"syncdata",8,&done) && done==8 &&
        !kernel_vfs_sync(&control->file,0,&observed));
    struct kernel_open_file_description *slot=control;
    assert(!kernel_open_file_acquire(slot) && !kernel_files_install_new_owned_at(&files,0,0,&slot));
    /* 先装热页，后端同步不应阻止同OFD的读和SEEK_CUR。 */
    assert(!kernel_open_file_pread(control,0,(char[8]){0},8,&done) && done==8 &&
        !kernel_page_cache_start_worker(cache) && !kernel_files_check_task_domain(&files,&mm));
    kernel_vfs_record_writeback_error(kernel_open_file_node(control),-KERNEL_EIO);
    uint64_t sequence=kernel_vfs_error_sequence(&control->file);
    assert(control->observed_writeback_error!=sequence);
    sync_entered=sync_resume=sync_progress=0;__atomic_store_n(&sync_pause,1,__ATOMIC_RELEASE);
    struct crossing first={.id=1,.shared=(unsigned)range_first},second={.id=2,.shared=(unsigned)!range_first},position={.id=3};
    pthread_t syncing,queued,reader;
    assert(!pthread_create(&syncing,NULL,crossing_sync,&first));
    while (!__atomic_load_n(&sync_entered,__ATOMIC_ACQUIRE)) sched_yield();
    assert(!pthread_create(&reader,NULL,sync_position_progress,&position));
    for (;;) {
        unsigned waiting;
        { KERNEL_RAW_SCOPE(guard,&control->offset_lock.lock.metadata);
          waiting=control->offset_lock.lock.pending_head!=NULL; }
        if (waiting) {
            fputs("sync scope regression: hot read queued on sync-owned offset lock\n",stderr);
            assert(!waiting);
        }
        if (__atomic_load_n(&sync_progress,__ATOMIC_ACQUIRE)) break;
        sched_yield();
    }
    assert(!pthread_join(reader,NULL) && control->offset==8);
    struct kernel_page_cache_concurrency_state before,after;
    kernel_page_cache_get_concurrency_state(cache,&before);
    assert(!before.running && !before.pending && !pthread_create(&queued,NULL,crossing_sync,&second));
    assert(!pthread_join(queued,NULL));
    assert(!second.status && second.result==-KERNEL_EIO && control->observed_writeback_error==sequence);
    __atomic_store_n(&sync_resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(syncing,NULL));
    assert(!first.status && !first.result &&
        control->observed_writeback_error==sequence && control->offset==8);
    mm_test_attach(0);mm_test_activate_task();
    assert(!kernel_files_sync(&files,0,0,&result) && !result);
    kernel_page_cache_get_concurrency_state(cache,&after);
    assert(!after.pending && !after.running && !after.entry_borrows &&
        after.executions_queued==after.executions_completed && control->references==2);
    assert(!kernel_files_release(&files) && !kernel_open_file_release(&control));
    kernel_page_cache_stop_worker(cache);
    printf("PASS %s waits outside OFD offset: hot read and seek progress, competing sync consumes one error, final owners\n",range_first?"range sync":"fsync");
}
static void bind(unsigned id)
{ mm_test_attach(id); mm_test_bind(&mm); mm_test_bind_files(&files); mm_test_context=context; }
static void mapped_source_write(void)
{
    int64_t result; size_t copied;
    unsigned char bytes[68];
    assert(kernel_open_file_size(control)==68);
    /* 目标尾页已缓存，来源别名尚未缺页；不能先关闭目标写入再等自身装入。 */
    assert(!kernel_files_pwrite(&files,&mm,0,shared_mapping,8,128,&result) && result==8 &&
        kernel_open_file_size(control)==136);
    assert(!kernel_files_ftruncate(&files,0,68,&result) && !result && kernel_open_file_size(control)==68);
    /* 首次读取尚未驻留的同文件映射；fault期间目标没有inode锁或写借用。 */
    assert(!kernel_files_pwrite(&files,&mm,0,shared_mapping,8,4,&result) && result==8);
    enum kernel_uaccess_status access=kernel_copy_from_user(&mm,bytes,shared_mapping,12,&copied);
    if (access || copied!=12 || memcmp(bytes,"origoriginal",12)) {
        fprintf(stderr,"shared source overlap: page=%u memory=%d access=%d copied=%zu bytes=",
            (unsigned)BOAROS_PAGE_SIZE,kernel_open_file_memory_backed(control),access,copied);
        for (unsigned i=0;i<12;i++) fprintf(stderr,"%02x",bytes[i]);
        struct kernel_mm_mapping mapping;
        assert(!kernel_mm_lookup(&mm,shared_mapping,&mapping));
        uint64_t cached; size_t valid;
        assert(!kernel_page_cache_lookup(kernel_open_file_page_cache(control),&control->file,0,&cached,&valid));
        fprintf(stderr," mapped=%llx cached=%llx cache-bytes=",(unsigned long long)mapping.physical_address,(unsigned long long)cached);
        for (unsigned i=0;i<12;i++) fprintf(stderr,"%02x",((unsigned char *)access_page(cached))[i]);
        assert(!physical_page_release(control->heap->page_allocator,cached));
        fputc('\n',stderr); assert(!"shared source overlap contents");
    }
    assert(!kernel_files_pwrite(&files,&mm,0,shared_mapping+4,8,0,&result) && result==8);
    assert(!kernel_copy_from_user(&mm,bytes,shared_mapping,8,&copied) && copied==8 &&
        !memcmp(bytes,"original",8));
    /* 来源位于旧EOF尾部：先复制，再清新洞，不能把来源先归零。 */
    assert(!kernel_copy_to_user(&mm,shared_mapping+96,"fromtail",8,&copied) && copied==8);
    assert(!kernel_files_pwrite(&files,&mm,0,shared_mapping+96,8,128,&result) && result==8 &&
        kernel_open_file_size(control)==136);
    assert(!kernel_copy_from_user(&mm,bytes,shared_mapping+68,sizeof(bytes),&copied) && copied==sizeof(bytes));
    if (!kernel_open_file_memory_backed(control)) for (size_t i=0;i<60;i++) assert(!bytes[i]);
    assert(!memcmp(bytes+60,"fromtail",8));
}
static void *read_and_write(void *unused)
{
    (void)unused; bind(1);
    int64_t result; size_t copied;
    assert(!kernel_files_read(&files,&mm,0,0x100000,8,&result) && result==8);
    char bytes[8];
    assert(!kernel_copy_from_user(&mm,bytes,0x100000,8,&copied) && copied==8 && !memcmp(bytes,"original",8));
    assert(!kernel_files_pwrite(&files,&mm,0,0x100000,8,32,&result) && result==8);
    assert(!kernel_files_lseek(&files,0,0,1,&result) && result==8);
    assert(!kernel_files_pread(&files,&mm,0,0x100000+BOAROS_PAGE_SIZE,8,32,&result) && result==8);
    assert(!kernel_copy_from_user(&mm,bytes,0x100000+BOAROS_PAGE_SIZE,8,&copied) && copied==8 && !memcmp(bytes,"original",8));
    if (shared_mapping) assert(!kernel_mm_msync(&mm,shared_mapping,BOAROS_PAGE_SIZE,4));
    if (!kernel_open_file_memory_backed(control)) {
        assert(!kernel_files_sync(&files,0,0,&result) && !result);
        assert(!kernel_files_ftruncate(&files,0,48,&result) && !result);
        assert(!kernel_files_fstat(&files,&mm,0,0x100080,&result) && !result);
        struct kernel_linux_stat stat;
        assert(!kernel_copy_from_user(&mm,&stat,0x100080,sizeof(stat),&copied) && copied==sizeof(stat) && stat.st_size==48);
    }
    if (!kernel_open_file_memory_backed(control)) {
        struct kernel_mm_user_pin pin={0};
        assert(!kernel_mm_pin_user_page(&mm,0x100000,KERNEL_MM_READ,&pin));
        assert(!kernel_files_pread(&files,&mm,0,0x100000,0,0,&result) && !result);
        kernel_mm_unpin_user_page(&pin);
        assert(!kernel_files_pread(&files,&mm,0,0x100000,0,0,&result) && !result);
    }
    unsigned char sentinel=0xa5;
    assert(!kernel_copy_to_user(&mm,0x100000+BOAROS_PAGE_SIZE,&sentinel,1,&copied) && copied==1);
    assert(!kernel_mm_mprotect(&mm,0x100000+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,0));
    assert(!kernel_files_pread(&files,&mm,0,0x100000+BOAROS_PAGE_SIZE-4,8,32,&result) && result==4);
    assert(!kernel_copy_from_user(&mm,bytes,0x100000+BOAROS_PAGE_SIZE-4,4,&copied) &&
        copied==4 && !memcmp(bytes,"orig",4));
    assert(!kernel_files_pwrite(&files,&mm,0,0x100000+BOAROS_PAGE_SIZE-4,8,64,&result) && result==4);
    assert(!kernel_mm_mprotect(&mm,0x100000+BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE));
    assert(!kernel_copy_from_user(&mm,&sentinel,0x100000+BOAROS_PAGE_SIZE,1,&copied) && copied==1 && sentinel==0xa5);
    uint64_t across=0x100000+BOAROS_PAGE_SIZE-4;
    assert(!kernel_files_pread(&files,&mm,0,across,8,32,&result) && result==8);
    assert(!kernel_files_pwrite(&files,&mm,0,across,8,56,&result) && result==8);
    assert(!kernel_open_file_pread(control,56,bytes,8,&copied) && copied==8 &&
        !memcmp(bytes,"original",8));
    assert(!kernel_io_context_current()->user_pins);
    mapped_source_write();
    assert(!kernel_files_dup(&files,0,&result) && result==1);
    assert(!kernel_files_close(&files,0,&result) && !result);
    assert(!kernel_files_close(&files,1,&result) && !result);
    mm_test_finish(); return 0;
}
static void *direct_read_actor(void *result)
{
    bind(1);kernel_cpu_current()->logical_id=1;
    assert(!kernel_files_pread(&files,&mm,0,direct_read_target,8,0,result));
    mm_test_finish();return NULL;
}
static void *direct_inode_actor(void *unused)
{
    (void)unused;bind(2);
    KERNEL_LOCK_SCOPE(writer);kernel_vfs_node_lock(kernel_open_file_node(control),&writer,1);
    __atomic_store_n(&direct_inode_held,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&direct_inode_release,__ATOMIC_ACQUIRE)) sched_yield();
    kernel_lock_release(&writer);mm_test_finish();return NULL;
}
static void direct_read_alias(void)
{
    uint64_t address;size_t copied;int64_t result;
    struct kernel_open_file_description *source=control;
    assert(!kernel_open_file_acquire(source));
    assert(!kernel_mm_mmap_file_private(&mm,&source,0x600000,BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_SHARED|KERNEL_MM_MAP_FIXED_NOREPLACE,&address) && !source);
    assert(!kernel_copy_to_user(&mm,address,"original",8,&copied));
    assert(!kernel_files_pread(&files,&mm,0,address+2,6,0,&result) && result==6);
    char bytes[8];assert(!kernel_copy_from_user(&mm,bytes,address,8,&copied) && !memcmp(bytes,"ororigin",8));
    assert(!kernel_copy_to_user(&mm,address,"original",8,&copied));
    direct_read_target=address;direct_read_pin_seen=direct_inode_held=direct_inode_release=0;
    pthread_t writer;assert(!pthread_create(&writer,NULL,direct_inode_actor,NULL));
    while (!__atomic_load_n(&direct_inode_held,__ATOMIC_ACQUIRE)) sched_yield();
    pthread_t reader;assert(!pthread_create(&reader,NULL,direct_read_actor,&result));
    while (!__atomic_load_n(&direct_read_pin_seen,__ATOMIC_ACQUIRE)) sched_yield();
    /* An independent MM editor removes permission while the inode writer is
     * paused. The reader must return its pin before waiting for that writer. */
    assert(!kernel_mm_mprotect(&mm,address,BOAROS_PAGE_SIZE,KERNEL_MM_READ));
    __atomic_store_n(&direct_inode_release,1,__ATOMIC_RELEASE);
    assert(!pthread_join(writer,NULL) && !pthread_join(reader,NULL) && result==-KERNEL_EFAULT);
    direct_read_target=0;
    assert(!kernel_mm_munmap(&mm,address,BOAROS_PAGE_SIZE));
    puts("PASS tmpfs direct read: shared-page overlap and inode-writer/MM-pin handshake");
}
static void file_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache)
{
    struct kernel_mm child={0};
    struct kernel_page_cache_concurrency_state before={0};
    int error; size_t done;
    files=(struct kernel_files){0};
    fs=(struct kernel_fs_context){0}; assert(!kernel_fs_context_create(&fs,mount,heap));
    assert(!kernel_open_file_create_mode(heap,mount,"/ordinary",0600,&control,&error) && !error);
    control->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&control->file));
    assert(!kernel_vfs_pwrite(&control->file,0,"original",8,&done) && done==8);
    uint64_t observed=0;
    assert(!kernel_vfs_sync(&control->file,0,&observed));
    shared_mapping=0;
    if (cache) {
        uint64_t address;
        assert(!kernel_mm_munmap(&mm,0x100000,2*BOAROS_PAGE_SIZE));
        assert(!kernel_mm_mmap_anonymous(&mm,0x100000,2*BOAROS_PAGE_SIZE,
            KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
        unsigned char marker=0x55; size_t copied;
        assert(!kernel_copy_to_user(&mm,0x100000,&marker,1,&copied) && copied==1);
        assert(!kernel_mm_fork(&child,&mm));
        assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(control)));
        assert(!kernel_page_cache_start_worker(cache));
        kernel_page_cache_get_concurrency_state(cache,&before);
    }
    struct kernel_open_file_description *source=control;
    assert(!kernel_open_file_acquire(source));
    assert(!kernel_file_mapping_prepare(kernel_open_file_node(control)));
    assert(!kernel_mm_mmap_file_private(&mm,&source,0x400000,BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_SHARED|KERNEL_MM_MAP_FIXED_NOREPLACE,&shared_mapping) && !source);
    assert(!kernel_files_create(&files,heap));
    struct kernel_open_file_description *slot=control;
    assert(!kernel_open_file_acquire(slot) && !kernel_files_install_new_owned_at(&files,0,0,&slot));
    assert(!kernel_files_check_task_domain(&files,&mm));
    if (!cache) {
        int64_t read_result;char bytes[8];size_t copied;
        assert(!kernel_copy_to_user(&mm,0x200000,"--------",8,&copied));
        watch_memory_staging=1;memory_staging_calls=0;
        assert(!kernel_files_pread(&files,&mm,0,0x200000,8,0,&read_result) && read_result==8);
        watch_memory_staging=0;
        assert(!kernel_copy_from_user(&mm,bytes,0x200000,8,&copied) && !memcmp(bytes,"original",8));
        assert(!memory_staging_calls);
        puts("PASS tmpfs read uses source pages directly without a payload staging page");
        assert(!kernel_vfs_ftruncate(&control->file,512));
        struct kernel_uaccess_iovec parts[64];
        for (unsigned i=0;i<64;i++) parts[i]=(struct kernel_uaccess_iovec){0x200000+8*i,8};
        assert(!kernel_copy_to_user(&mm,0x100200,parts,sizeof(parts),&copied));
        watch_memory_staging=1;memory_lookup_calls=0;
        assert(!kernel_files_preadv(&files,&mm,0,0x100200,64,0,&read_result) && read_result==512);
        watch_memory_staging=0;assert(memory_lookup_calls==1);
        assert(!kernel_copy_from_user(&mm,bytes,0x200000,8,&copied) && !memcmp(bytes,"original",8));
        for (unsigned at=8;at<512;at+=8) {
            assert(!kernel_copy_from_user(&mm,bytes,0x200000+at,8,&copied));
            for (unsigned j=0;j<8;j++) assert(!bytes[j]);
        }
        assert(!kernel_vfs_ftruncate(&control->file,3U*BOAROS_PAGE_SIZE));
        uint64_t before=physical_page_available(mm.allocator);
        assert(!kernel_files_pread(&files,&mm,0,0x200000,BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,&read_result) && read_result==BOAROS_PAGE_SIZE);
        assert(physical_page_available(mm.allocator)==before);
        for (size_t at=0;at<BOAROS_PAGE_SIZE;at+=sizeof(bytes)) {
            assert(!kernel_copy_from_user(&mm,bytes,0x200000+at,sizeof(bytes),&copied));
            for (size_t i=0;i<sizeof(bytes);i++) assert(!bytes[i]);
        }
        assert(!kernel_vfs_ftruncate(&control->file,8));
        direct_read_alias();
    }
    pthread_t actor; assert(!pthread_create(&actor,0,read_and_write,0) && !pthread_join(actor,0));
    mm_test_attach(0); mm_test_activate_task();
    assert(!kernel_files_release(&files));
    assert(!kernel_fs_context_release(&fs));
    if (child.state==KERNEL_MM_LIVE) {
        unsigned char marker=0; size_t copied;
        assert(!kernel_copy_from_user(&child,&marker,0x100000,1,&copied) && copied==1 && marker==0x55);
        assert(!kernel_mm_release(&child));
    }
    if (shared_mapping) assert(!kernel_mm_munmap(&mm,shared_mapping,BOAROS_PAGE_SIZE));
    assert(control->references==1);
    if (cache) {
        struct kernel_page_cache_concurrency_state state;
        kernel_page_cache_get_concurrency_state(cache,&state);
        assert(state.executions_queued==before.executions_queued &&
               state.executions_completed==state.executions_queued && !state.pending && !state.running);
    }
    char bytes[8];
    assert(!kernel_open_file_pread(control,32,bytes,8,&done) && done==8 && !memcmp(bytes,"original",8));
    assert(!kernel_open_file_pread(control,64,bytes,4,&done) && done==4 && !memcmp(bytes,"orig",4));
    assert(!kernel_open_file_release(&control));
    if (cache) kernel_page_cache_stop_worker(cache);
    puts(cache?"PASS cross-CPU ext4 file I/O, shared offset, positioned prefix and CPU0 final owner":
        "PASS cross-CPU tmpfs file I/O, shared offset, positioned prefix and CPU0 final owner");
}
static unsigned mincore_pause,mincore_entered,mincore_continue,mincore_checks;
static uint64_t mincore_address;
int __real_kernel_vfs_file_mincore_allowed(const struct kernel_vfs_file *);
int __wrap_kernel_vfs_file_mincore_allowed(const struct kernel_vfs_file *file)
{
    __atomic_add_fetch(&mincore_checks,1,__ATOMIC_RELAXED);
    if (__atomic_exchange_n(&mincore_pause,0,__ATOMIC_ACQ_REL)) {
        __atomic_store_n(&mincore_entered,1,__ATOMIC_RELEASE);
        while (!__atomic_load_n(&mincore_continue,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return __real_kernel_vfs_file_mincore_allowed(file);
}
static void *mincore_last_source(void *unused)
{
    (void)unused;mm_test_attach(1);mm_test_activate_task();mm_test_bind(&mm);
    unsigned char value;unsigned completed;
    assert(kernel_mm_mincore(&mm,mincore_address,1,&value,&completed)==-KERNEL_ENOMEM&&!completed);
    mm_test_finish();return 0;
}
static uint64_t advise_address;
static void *advise_last_source(void *unused)
{
    (void)unused;mm_test_attach(1);mm_test_activate_task();mm_test_bind(&mm);
    assert(!kernel_mm_madvise(&mm,advise_address,BOAROS_PAGE_SIZE,3));
    mm_test_finish();return 0;
}
static void madvise_file_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,struct kernel_page_cache *cache)
{
    struct kernel_open_file_description *file=0;int error;size_t done;
    assert(!kernel_open_file_create_mode(heap,mount,"/advise-fault",0600,&file,&error)&&!error);
    unsigned char bytes[BOAROS_PAGE_SIZE];memset(bytes,0x43,sizeof(bytes));
    assert(!kernel_vfs_pwrite(&file->file,0,bytes,sizeof(bytes),&done)&&done==sizeof(bytes));
    uint64_t observed=0;assert(!kernel_vfs_sync(&file->file,0,&observed));
    assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(file)));
    struct kernel_open_file_description *source=file;assert(!kernel_open_file_acquire(source));
    assert(!kernel_mm_mmap_file_private(&mm,&source,0x500000,BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ,KERNEL_MM_MAP_FIXED_NOREPLACE,&advise_address)&&!source);
    struct kernel_mm_mapping pte;
    fail_memlock_read=1;assert(!kernel_mm_madvise(&mm,advise_address,BOAROS_PAGE_SIZE,3));fail_memlock_read=0;
    assert(kernel_mm_lookup(&mm,advise_address,&pte)==KERNEL_MM_STATUS_NOT_MAPPED);
    assert(!kernel_mm_madvise(&mm,advise_address,BOAROS_PAGE_SIZE,3));
    assert(kernel_mm_lookup(&mm,advise_address,&pte)==KERNEL_MM_STATUS_NOT_MAPPED);
    unsigned char resident=0;unsigned completed=0;
    assert(!kernel_mm_mincore(&mm,advise_address,1,&resident,&completed)&&resident&&completed==1);
    assert(!kernel_mm_resolve_user_fault(&mm,advise_address,KERNEL_MM_READ));
    assert(!kernel_mm_madvise(&mm,advise_address,BOAROS_PAGE_SIZE,4));
    assert(kernel_mm_lookup(&mm,advise_address,&pte)==KERNEL_MM_STATUS_NOT_MAPPED);
    assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(file)));
    struct kernel_vfs_node *node=kernel_open_file_node(file);assert(!kernel_vfs_node_acquire(node));
    access_entered=resume_access=0;__atomic_store_n(&pause_access,1,__ATOMIC_RELEASE);
    pthread_t reader;assert(!pthread_create(&reader,0,advise_last_source,0));
    while(!__atomic_load_n(&access_entered,__ATOMIC_ACQUIRE))sched_yield();
    struct kernel_open_file_description *borrowed=file;
    assert(!kernel_mm_munmap(&mm,advise_address,BOAROS_PAGE_SIZE)&&!kernel_open_file_release(&file));
    assert(node->open_files&&borrowed->references==1);
    __atomic_store_n(&resume_access,1,__ATOMIC_RELEASE);assert(!pthread_join(reader,0));
    kernel_vfs_drop_caches(node->instance->heap->page_allocator,2U); /* Drop the independent cached name. */
    assert(!node->open_files&&!kernel_vfs_node_release(&node));
    puts("PASS madvise warms cache without PTE; advice I/O failure and last-unmap source owners returned");
}
static void memlock_file_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,struct kernel_page_cache *cache)
{
    struct kernel_open_file_description *file=0;int error;size_t done;
    assert(!kernel_open_file_create_mode(heap,mount,"/lock-fault",0600,&file,&error)&&!error);
    unsigned char bytes[BOAROS_PAGE_SIZE];memset(bytes,0x51,sizeof(bytes));
    assert(!kernel_vfs_pwrite(&file->file,0,bytes,sizeof(bytes),&done)&&done==sizeof(bytes));
    uint64_t observed=0;assert(!kernel_vfs_sync(&file->file,0,&observed));
    assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(file)));
    struct kernel_open_file_description *source=file;assert(!kernel_open_file_acquire(source));
    uint64_t address;assert(!kernel_mm_mmap_file_private(&mm,&source,0x500000,BOAROS_PAGE_SIZE,0,
        KERNEL_MM_READ,KERNEL_MM_MAP_FIXED_NOREPLACE,&address)&&!source);
    unsigned char resident=0xaa;unsigned completed=0,before=memlock_reads;
    assert(!kernel_mm_mincore(&mm,address,1,&resident,&completed)&&completed==1&&!resident&&memlock_reads==before);
    fail_memlock_read=1;assert(kernel_mm_mlock(&mm,address,BOAROS_PAGE_SIZE,0)==-KERNEL_ENOMEM);fail_memlock_read=0;
    struct kernel_mm_proc_memory memory;assert(!kernel_mm_proc_memory_snapshot(&mm,&memory)&&memory.locked_bytes==BOAROS_PAGE_SIZE);
    assert(!kernel_mm_mincore(&mm,address,1,&resident,&completed)&&!resident);
    assert(!kernel_page_cache_invalidate_node(cache,kernel_open_file_node(file)));
    assert(!kernel_mm_mlock(&mm,address,BOAROS_PAGE_SIZE,0));
    unsigned checks=__atomic_load_n(&mincore_checks,__ATOMIC_RELAXED);
    assert(!kernel_mm_mincore(&mm,address,1,&resident,&completed)&&completed==1&&resident);
    assert(__atomic_load_n(&mincore_checks,__ATOMIC_RELAXED)==checks);
    /* Drop the translation, keeping the mapping. The next residency
     * query must borrow the actual file while unmap retires its owner. */
    assert(!kernel_mm_munlock(&mm,address,BOAROS_PAGE_SIZE));
    assert(!kernel_mm_madvise(&mm,address,BOAROS_PAGE_SIZE,4));
    struct kernel_vfs_node *node=kernel_open_file_node(file);assert(!kernel_vfs_node_acquire(node));
    mincore_address=address;mincore_entered=mincore_continue=0;mincore_pause=1;
    pthread_t reader;assert(!pthread_create(&reader,0,mincore_last_source,0));
    while (!__atomic_load_n(&mincore_entered,__ATOMIC_ACQUIRE)) sched_yield();
    struct kernel_open_file_description *borrowed=file;
    assert(!kernel_mm_munmap(&mm,address,BOAROS_PAGE_SIZE)&&!kernel_open_file_release(&file));
    assert(node->open_files&&borrowed->references==1);
    __atomic_store_n(&mincore_continue,1,__ATOMIC_RELEASE);assert(!pthread_join(reader,0));
    kernel_vfs_drop_caches(node->instance->heap->page_allocator,2U); /* Drop the independent cached name. */
    assert(!node->open_files&&!kernel_vfs_node_release(&node));
    assert(!kernel_mm_proc_memory_snapshot(&mm,&memory)&&!memory.locked_bytes);
    puts("PASS mlock file I/O failure keeps policy; mincore no I/O; last-source borrow drained after unmap");
}
static void initialize(struct physical_page_allocator *pages,struct kernel_heap *heap,void *pool,size_t size)
{
    struct boot_memory_layout layout={.usable_count=1,.usable={{(uintptr_t)pool,size}}};
    assert(!physical_page_allocator_init(pages,&layout) && !physical_page_allocator_bind_access(pages,access_page) &&
        !physical_page_allocator_finalize(pages) && !kernel_heap_init(heap,pages,page_address));
}
static void sendfile_pipe_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};
    struct kernel_open_file_description *source=0;
    int error;int64_t result;size_t done;
    unsigned char data[BOAROS_PAGE_SIZE+43],actual[BOAROS_PAGE_SIZE+17];
    for (size_t i=0;i<sizeof(data);i++) data[i]=(unsigned char)(i*17U+3U);
    assert(!kernel_open_file_create_mode(heap,mount,"/sendfile-source",0600,&source,&error) && !error);
    source->open_flags=2;assert(!kernel_vfs_file_acquire_write(&source->file));
    assert(!kernel_vfs_pwrite(&source->file,0,data,sizeof(data),&done) && done==sizeof(data));
    struct kernel_open_file_description *source_file=source;
    assert(!kernel_files_create(&local,heap) && !kernel_files_install_new_owned_at(&local,0,0,&source));
    assert(!kernel_files_pipe2(&local,&mm,0x200000,KERNEL_FILES_O_NONBLOCK,&result) && !result);
    int pair[2];assert(!kernel_copy_from_user(&mm,pair,0x200000,sizeof(pair),&done) && done==sizeof(pair));
    int64_t offset=13;assert(!kernel_copy_to_user(&mm,0x200080,&offset,sizeof(offset),&done));
    assert(!kernel_files_sendfile(&local,&mm,pair[1],0,0x200080,sizeof(actual),&result) && result==sizeof(actual));
    assert(!kernel_copy_from_user(&mm,&offset,0x200080,sizeof(offset),&done) && offset==13+(int64_t)sizeof(actual));
    assert(!kernel_files_read(&local,&mm,pair[0],0x200000,sizeof(actual),&result) && result==sizeof(actual));
    assert(!kernel_copy_from_user(&mm,actual,0x200000,sizeof(actual),&done) && done==sizeof(actual) &&
        !memcmp(actual,data+13,sizeof(actual)));
    assert(!kernel_vfs_ftruncate(&source_file->file,4U*BOAROS_PAGE_SIZE));
    uint64_t physical;size_t valid;
    int memory=kernel_open_file_memory_backed(source_file);
    if (memory) assert(kernel_open_file_lookup_page(source_file,2,&physical,&valid)==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND);
    offset=2U*BOAROS_PAGE_SIZE+7U;
    assert(!kernel_copy_to_user(&mm,0x200080,&offset,sizeof(offset),&done));
    assert(!kernel_files_sendfile(&local,&mm,pair[1],0,0x200080,17,&result) && result==17);
    assert(!kernel_files_read(&local,&mm,pair[0],0x200000,17,&result) && result==17);
    assert(!kernel_copy_from_user(&mm,actual,0x200000,17,&done) && done==17);
    for (size_t i=0;i<17;i++) assert(!actual[i]);
    if (memory) assert(kernel_open_file_lookup_page(source_file,2,&physical,&valid)==KERNEL_PAGE_CACHE_STATUS_NOT_FOUND);
    assert(!kernel_files_release(&local));
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
    puts("PASS sendfile source-page borrow: unaligned cross-page pipe content, sparse zero bytes and explicit offset");
}

/* Exercise the actual atomic publication used by F_SETFL at a deterministic
 * post-route/pre-copy boundary. This ext4 fixture tests request snapshots;
 * legal FAT open/F_SETFL admission is covered by the FAT syscall guest. */
static struct kernel_open_file_description *copy_flags_source,*copy_flags_target;
static unsigned copy_flags_pause,copy_flags_resume;
enum kernel_page_cache_status __real_kernel_page_cache_get_batch(
    struct kernel_page_cache *,const struct kernel_vfs_file *,uint64_t,
    struct kernel_page_cache_read_page *,size_t,int);
enum kernel_page_cache_status __wrap_kernel_page_cache_get_batch(
    struct kernel_page_cache *cache,const struct kernel_vfs_file *file,uint64_t first,
    struct kernel_page_cache_read_page *pages,size_t count,int no_reuse)
{
    enum kernel_page_cache_status result=__real_kernel_page_cache_get_batch(cache,file,first,pages,count,no_reuse);
    if (copy_flags_source && file==&copy_flags_source->file &&
        !__atomic_exchange_n(&copy_flags_pause,1,__ATOMIC_ACQ_REL)) {
        while (!__atomic_load_n(&copy_flags_resume,__ATOMIC_ACQUIRE)) sched_yield();
    }
    return result;
}
static void *publish_copy_flags(void *argument)
{
    (void)argument;
    while (!__atomic_load_n(&copy_flags_pause,__ATOMIC_ACQUIRE)) sched_yield();
    kernel_open_file_set_status_flags(copy_flags_source,KERNEL_FILES_O_DIRECT);
    kernel_open_file_set_status_flags(copy_flags_target,KERNEL_FILES_O_DIRECT);
    __atomic_store_n(&copy_flags_resume,1,__ATOMIC_RELEASE);
    return NULL;
}

static unsigned ext4_direct_paused,ext4_direct_resume;
static void ext4_direct_pause(void *owner,struct kernel_vfs_node *node,uint64_t first,uint64_t last)
{
    (void)owner;(void)node;(void)first;(void)last;
    __atomic_store_n(&ext4_direct_paused,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&ext4_direct_resume,__ATOMIC_ACQUIRE)) sched_yield();
}
static void ext4_direct_truncated(void *owner,struct kernel_vfs_node *node,uint64_t size)
{(void)owner;(void)node;(void)size;}
static void *ext4_direct_reader(void *file)
{
    mm_test_attach(1);unsigned char data[512];size_t done;
    assert(!kernel_vfs_direct_pread(file,0,data,sizeof(data),&done) && done==sizeof(data));
    assert(data[0]=='B');for(unsigned i=1;i<sizeof(data);i++) assert(data[i]==0x61);
    return NULL;
}
static void *ext4_direct_truncater(void *file)
{mm_test_attach(2);assert(!kernel_vfs_ftruncate(file,0));return NULL;}
static void ext4_direct_truncate_race(struct kernel_vfs_file *file)
{
    struct kernel_vfs_node *node=kernel_vfs_file_node(file);
    assert(!kernel_file_mapping_prepare(node));
    struct kernel_file_mapping mapping={.node=node,.owner=file,
        .truncate=ext4_direct_truncated,.invalidate_range=ext4_direct_pause};
    assert(!kernel_file_mapping_register(&mapping));
    ext4_direct_paused=ext4_direct_resume=0;pthread_t reader,truncater;
    assert(!pthread_create(&reader,NULL,ext4_direct_reader,file));
    while (!__atomic_load_n(&ext4_direct_paused,__ATOMIC_ACQUIRE)) sched_yield();
    uint64_t epoch;assert(kernel_file_mapping_epoch(node,&epoch)==-KERNEL_EBUSY);
    assert(!pthread_create(&truncater,NULL,ext4_direct_truncater,file));
    int waiting=0;
    while (!waiting) {
        KERNEL_RAW_SCOPE(guard,&node->write_operation.lock.metadata);
        waiting=node->write_operation.lock.pending_head!=NULL;
    }
    __atomic_store_n(&ext4_direct_resume,1,__ATOMIC_RELEASE);
    assert(!pthread_join(reader,NULL) && !pthread_join(truncater,NULL));
    assert(!kernel_file_mapping_epoch(node,&epoch));kernel_file_mapping_unregister(&mapping);
    assert(!node->size);
}

static void ext4_direct_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_open_file_description *file=NULL;
    int error;
    if (getenv("FILE_IO_NOJOURNAL")) {
        assert(!kernel_open_file_create(heap,mount,"/direct-file",&file,&error) && !error);
    } else assert(!kernel_open_file_create_mode(heap,mount,"/direct-file",0600,&file,&error) && !error);
    file->open_flags=2|KERNEL_FILES_O_DIRECT;
    assert(kernel_vfs_direct_alignment(&file->file)==512);
    assert(!kernel_vfs_file_acquire_write(&file->file));
    unsigned char data[512] __attribute__((aligned(512)));
    memset(data,0x61,sizeof(data));size_t done=0;
    {KERNEL_LOCK_SCOPE(operation);kernel_vfs_file_write_lock(&file->file,&operation);
    assert(!kernel_vfs_pwrite_direct(&file->file,0,data,sizeof(data),&done,&operation) && done==sizeof(data));}
    assert(!kernel_vfs_pwrite(&file->file,0,"B",1,&done) && done==1);
    assert(!kernel_vfs_direct_pread(&file->file,0,data,sizeof(data),&done) && done==sizeof(data) && data[0]=='B');
    assert(!kernel_page_cache_resident(kernel_open_file_page_cache(file),&file->file,0));
    memset(data,0x63,sizeof(data));
    {KERNEL_LOCK_SCOPE(operation);kernel_vfs_file_write_lock(&file->file,&operation);
    assert(!kernel_vfs_pwrite_direct(&file->file,2*BOAROS_PAGE_SIZE,data,sizeof(data),&done,&operation) && done==sizeof(data));}
    memset(data,0x7f,sizeof(data));
    assert(!kernel_vfs_direct_pread(&file->file,BOAROS_PAGE_SIZE,data,sizeof(data),&done) && done==sizeof(data));
    for (unsigned i=0;i<sizeof(data);i++) assert(!data[i]);
    ext4_direct_truncate_race(&file->file);
    assert(!kernel_open_file_release(&file));
    if (!getenv("FILE_IO_NOJOURNAL")) assert(!kernel_vfs_unlink(mount,"/direct-file"));
    puts("PASS ext4 direct: growth, dirty cached owner handoff, sparse media read, no VFS cache residency and queued truncate after closed epoch");
}

static void cached_copy_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};
    struct kernel_open_file_description *in=NULL,*out=NULL;
    unsigned char data[3*BOAROS_PAGE_SIZE+37],actual[sizeof(data)];
    int error;int64_t result;size_t done;
    for (size_t i=0;i<sizeof(data);i++) data[i]=(unsigned char)(i^(i>>8));
    assert(!kernel_files_create(&local,heap));
    assert(!kernel_open_file_create_mode(heap,mount,"/cached-copy-src",0600,&in,&error) && !error);
    assert(!kernel_open_file_create_mode(heap,mount,"/cached-copy-dst",0600,&out,&error) && !error);
    in->open_flags=out->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&in->file) && !kernel_vfs_file_acquire_write(&out->file));
    assert(!kernel_vfs_pwrite(&in->file,0,data,sizeof(data),&done) && done==sizeof(data));
    in->offset=19;out->offset=37;
    struct kernel_open_file_description *src=in,*dst=out;
    assert(!kernel_files_install_new_owned_at(&local,0,0,&in));
    assert(!kernel_files_install_new_owned_at(&local,1,0,&out));
    copy_flags_source=src;copy_flags_target=dst;copy_flags_pause=copy_flags_resume=0;
    pthread_t publisher;assert(!pthread_create(&publisher,NULL,publish_copy_flags,NULL));
    watch_memory_staging=1;memory_staging_calls=0;
    assert(!kernel_files_copy_range(&local,&mm,0,0,1,0,sizeof(data),0,&result) &&
        result==sizeof(data)-19);
    watch_memory_staging=0;
    assert(!pthread_join(publisher,NULL) && copy_flags_pause && copy_flags_resume);
    assert((kernel_open_file_flags(src)&KERNEL_FILES_O_DIRECT) &&
        (kernel_open_file_flags(dst)&KERNEL_FILES_O_DIRECT));
    copy_flags_source=copy_flags_target=NULL;
    kernel_open_file_set_status_flags(src,0);kernel_open_file_set_status_flags(dst,0);
    assert(src->offset==sizeof(data) && dst->offset==sizeof(data)+18);
    assert(!kernel_vfs_pread(&dst->file,37,actual,sizeof(data)-19,&done,NULL) &&
        done==sizeof(data)-19 && !memcmp(actual,data+19,done));
    assert(!memory_staging_calls && "cached file copy must not stage the payload");
    assert(!kernel_files_release(&local));
    puts("PASS cached file copy: concurrent DIRECT publication retains request snapshot, data/EOF/offsets without staging");
}

static void vector_boundaries(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};
    struct kernel_open_file_description *file=NULL;
    int error; int64_t result; size_t copied,written;
    assert(!kernel_files_create(&local,heap));
    assert(!kernel_open_file_create_mode(heap,mount,"/vector-boundaries",0600,&file,&error) && !error);
    file->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&file->file));
    assert(!kernel_vfs_pwrite(&file->file,0,"x",1,&written) && written==1);
    assert(!kernel_files_install_new_owned_at(&local,0,0,&file));
    const struct {
        uint64_t base,length,count;
        int64_t read_result,write_result;
    } cases[]={
        {ARCH_MMU_USER_LIMIT,0,1,0,0},
        {ARCH_MMU_USER_LIMIT+1,0,1,-KERNEL_EFAULT,-KERNEL_EFAULT},
        {UINT64_MAX,0,0,0,0},
        {0x100000,INT64_MAX,1,1,2*BOAROS_PAGE_SIZE},
        {0x100000,UINT64_MAX,1,-KERNEL_EINVAL,-KERNEL_EINVAL},
        {0x100000,INT64_MAX,2,-KERNEL_EFAULT,-KERNEL_EFAULT},
    };
    for (unsigned i=0;i<sizeof(cases)/sizeof(cases[0]);i++) {
        struct kernel_uaccess_iovec iov[2]={{cases[i].base,cases[i].length},{0x100000,1}};
        assert(!kernel_copy_to_user(&mm,0x200080,iov,sizeof(iov),&copied) && copied==sizeof(iov));
        uint64_t user_iov=cases[i].count?0x200080:UINT64_MAX;
        assert(!kernel_files_lseek(&local,0,0,0,&result) && !result);
        assert(!kernel_files_readv(&local,&mm,0,user_iov,cases[i].count,&result) && result==cases[i].read_result);
        assert(!kernel_files_lseek(&local,0,0,0,&result) && !result);
        assert(!kernel_files_writev(&local,&mm,0,user_iov,cases[i].count,&result) && result==cases[i].write_result);
        /* Keep the next case's EOF independent of an earlier accepted prefix. */
        assert(!kernel_files_ftruncate(&local,0,1,&result) && !result);
    }
    struct kernel_uaccess_iovec many[1024]={0};
    const unsigned counts[]={8,9,1024,1025};
    for (unsigned i=0;i<4;i++) {
        unsigned count=counts[i];
        assert(!kernel_copy_to_user(&mm,0x200000,many,sizeof(many),&copied) && copied==sizeof(many));
        iov_allocation_size=count*sizeof(many[0]);
        for (unsigned op=0;op<4;op++) {
            iov_allocations=0;
            enum kernel_files_status status=op==0?kernel_files_readv(&local,&mm,0,0x200000,count,&result):
                op==1?kernel_files_preadv(&local,&mm,0,0x200000,count,0,&result):
                op==2?kernel_files_writev(&local,&mm,0,0x200000,count,&result):
                      kernel_files_pwritev(&local,&mm,0,0x200000,count,0,&result);
            assert(!status && result==(count>1024?-KERNEL_EINVAL:0));
            assert(iov_allocations==(count>8 && count<=1024));
        }
        iov_allocation_size=0;
    }
    /* 堆失败与描述符缺页均不能提交数据；四个入口共享同一导入约束。 */
    for (unsigned failure=0;failure<2;failure++) for (unsigned op=0;op<4;op++) {
        iov_allocation_size=9*sizeof(many[0]);iov_allocations=0;iov_allocation_failure=failure;
        uint64_t address=failure?0x200000:0x200000+4*BOAROS_PAGE_SIZE-8;
        enum kernel_files_status status=op==0?kernel_files_readv(&local,&mm,0,address,9,&result):
            op==1?kernel_files_preadv(&local,&mm,0,address,9,0,&result):
            op==2?kernel_files_writev(&local,&mm,0,address,9,&result):
                  kernel_files_pwritev(&local,&mm,0,address,9,0,&result);
        assert(!status && result==(failure?-KERNEL_ENOMEM:-KERNEL_EFAULT) && iov_allocations==1);
        iov_allocation_size=0;iov_allocation_failure=0;
    }
    for (unsigned order=0;order<2;order++) {
        struct kernel_uaccess_iovec tail[]={{0,KERNEL_FILES_MAX_RW_COUNT},{UINT64_MAX,order?UINT64_MAX:1}};
        assert(!kernel_copy_to_user(&mm,0x200000,tail,sizeof(tail),&copied));
        assert(!kernel_files_readv(&local,&mm,0,0x200000,2,&result) && result==(order?-KERNEL_EINVAL:-KERNEL_EFAULT));
        assert(!kernel_files_writev(&local,&mm,0,0x200000,2,&result) && result==(order?-KERNEL_EINVAL:-KERNEL_EFAULT));
    }
    assert(!kernel_files_ftruncate(&local,0,2,&result) && !result);
    struct kernel_uaccess_iovec partial[]={{0x100000,1},{0x300000,1}};
    assert(!kernel_copy_to_user(&mm,0x200000,partial,sizeof(partial),&copied));
    assert(!kernel_files_preadv(&local,&mm,0,0x200000,2,0,&result) && result==1);
    assert(!kernel_files_pwritev(&local,&mm,0,0x200000,2,0,&result) && result==1);
    assert(!kernel_files_release(&local));
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
    puts("PASS vector boundaries: 8/9/1024/1025, allocation counts/OOM, descriptor fault, illegal clipped tail, signed-length ordering and partial data");
}

static void write_sequence_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};
    struct kernel_open_file_description *file=NULL;
    int error;int64_t result;size_t copied,written;
    assert(!kernel_files_create(&local,heap));
    assert(!kernel_open_file_create_mode(heap,mount,"/write-sequence",0600,&file,&error) && !error);
    file->open_flags=2;
    assert(!kernel_vfs_file_acquire_write(&file->file));
    struct kernel_open_file_description *slot=file;
    assert(!kernel_files_install_new_owned_at(&local,0,0,&slot));
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    const struct kernel_uaccess_iovec iov[]={{0x100000,4},{0x100004,4}};
    assert(!kernel_copy_to_user(&mm,0x100000,"sequence",8,&copied) && copied==8);
    assert(!kernel_copy_to_user(&mm,0x200000,iov,sizeof(iov),&copied) && copied==sizeof(iov));
    for (unsigned append=0;append<2;append++) for (unsigned mode=0;mode<4;mode++) {
        assert(!kernel_files_ftruncate(&local,0,0,&result) && !result);
        assert(!kernel_vfs_pwrite(&file->file,0,"seed",4,&written) && written==4);
        assert(!kernel_files_lseek(&local,0,2,0,&result) && result==2);
        kernel_open_file_set_status_flags(file,append?KERNEL_FILES_O_APPEND:0);
        write_sequence_queries=write_sequence_acquisitions=0;
        write_sequence_lock=&node->write_operation.lock;
        enum kernel_files_status status=mode==0?kernel_files_write(&local,&mm,0,0x100000,8,&result):
            mode==1?kernel_files_pwrite(&local,&mm,0,0x100000,8,1,&result):
            mode==2?kernel_files_writev(&local,&mm,0,0x200000,2,&result):
                    kernel_files_pwritev(&local,&mm,0,0x200000,2,1,&result);
        write_sequence_lock=NULL;
        assert(!status && result==8 && write_sequence_queries==1 && write_sequence_acquisitions==1);
        size_t offset=append?4:(mode&1)?1:2;
        unsigned char expected[12]="seed",actual[12]={0};
        memcpy(expected+offset,"sequence",8);
        assert(kernel_open_file_size(file)==offset+8 && file->offset==((mode&1)?2:offset+8));
        assert(!kernel_open_file_pread(file,0,actual,sizeof(actual),&copied) && copied==offset+8 &&
            !memcmp(expected,actual,copied));
        assert(file->references==1 && !kernel_io_context_current()->locks &&
            !kernel_io_context_current()->user_pins && !kernel_io_context_current()->cache_writes);
    }
    assert(!kernel_files_release(&local));
    puts("PASS scalar/vector write and pwrite: one write-sequence owner, append EOF, positioned offset and returned resources");
}

static void write_page_fragments(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};
    struct kernel_open_file_description *file=NULL;
    int error;int64_t result;size_t copied,written;
    unsigned char source[BOAROS_PAGE_SIZE],expected[BOAROS_PAGE_SIZE],actual[BOAROS_PAGE_SIZE];
    struct kernel_uaccess_iovec iov[64];
    size_t fragment=BOAROS_PAGE_SIZE/64;
    for (size_t i=0;i<sizeof(source);i++) source[i]=(unsigned char)(i*13+i/fragment);
    for (unsigned i=0;i<64;i++) {
        size_t at=((i*17)%64)*fragment;
        iov[i]=(struct kernel_uaccess_iovec){0x100000+at,fragment};
        memcpy(expected+i*fragment,source+at,fragment);
    }
    assert(!kernel_copy_to_user(&mm,0x100000,source,sizeof(source),&copied) && copied==sizeof(source));
    assert(!kernel_copy_to_user(&mm,0x200000,iov,sizeof(iov),&copied) && copied==sizeof(iov));
    assert(!kernel_files_create(&local,heap));
    assert(!kernel_open_file_create_mode(heap,mount,"/write-page-fragments",0600,&file,&error) && !error);
    file->open_flags=2;assert(!kernel_vfs_file_acquire_write(&file->file));
    assert(!kernel_vfs_pwrite(&file->file,0,source,sizeof(source),&written) && written==sizeof(source));
    struct kernel_open_file_description *owned=file;
    assert(!kernel_files_install_new_owned_at(&local,0,0,&owned));
    for (unsigned append=0;append<2;append++) {
        if (append) assert(!kernel_files_ftruncate(&local,0,0,&result) && !result);
        kernel_open_file_set_status_flags(file,append?KERNEL_FILES_O_APPEND:0);
        assert(!kernel_files_lseek(&local,0,0,0,&result) && !result);
        write_source_pins=0;watch_write_source=1;
        assert(!kernel_files_writev(&local,&mm,0,0x200000,64,&result) && result==BOAROS_PAGE_SIZE);
        watch_write_source=0;
        assert(write_source_pins==1 && "same source page must stay pinned across its iovec fragments");
        assert(!kernel_open_file_pread(file,0,actual,sizeof(actual),&copied) && copied==sizeof(actual));
        assert(!memcmp(actual,expected,sizeof(actual)) && file->offset==BOAROS_PAGE_SIZE);
        assert(!kernel_io_context_current()->locks && !kernel_io_context_current()->user_pins &&
            !kernel_io_context_current()->cache_writes);
    }
    assert(!kernel_files_release(&local));
    puts("PASS writev target page: 64 shuffled fragments, one source pin, overwrite/append content and owners");
}

static void sparse_writeback_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_open_file_description *file=NULL;int error;size_t done;
    assert(!kernel_open_file_create_mode(heap,mount,"/sparse-writeback",0600,&file,&error) && !error);
    file->open_flags=2;assert(!kernel_vfs_file_acquire_write(&file->file));
    struct kernel_vfs_node *node=kernel_open_file_node(file);
    size_t block=node->instance->writeback_block_size;
    if (BOAROS_PAGE_SIZE<4*block) {assert(!kernel_open_file_release(&file));return;}
    unsigned char bytes[BOAROS_PAGE_SIZE],actual[BOAROS_PAGE_SIZE];memset(bytes,0x59,sizeof(bytes));
    assert(!kernel_vfs_pwrite(&file->file,0,bytes,sizeof(bytes),&done) && done==sizeof(bytes));
    uint64_t observed=kernel_vfs_error_sequence(&file->file);
    assert(!kernel_vfs_sync(&file->file,0,&observed));
    bytes[13]=0x61;bytes[BOAROS_PAGE_SIZE-block+13]=0x62;
    assert(!kernel_vfs_pwrite(&file->file,13,&bytes[13],1,&done) && done==1);
    assert(!kernel_vfs_pwrite(&file->file,BOAROS_PAGE_SIZE-block+13,&bytes[BOAROS_PAGE_SIZE-block+13],1,&done) && done==1);
    sparse_spans=sparse_source_bytes=0;watch_sparse_node=node;
    assert(!kernel_vfs_sync(&file->file,0,&observed));
    watch_sparse_node=NULL;
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    assert(sparse_spans==2 && sparse_source_bytes==2*block && "sparse writeback must omit untouched middle filesystem blocks");
#else
    assert(sparse_spans==1 && sparse_source_bytes==BOAROS_PAGE_SIZE);
#endif
    assert(!kernel_open_file_pread(file,0,actual,sizeof(actual),&done) && done==sizeof(actual));
    assert(!memcmp(actual,bytes,sizeof(bytes)));
    assert(!kernel_open_file_release(&file));
#if BOAROS_PAGE_CACHE_DIRTY_BLOCKS
    puts("PASS sparse writeback: separate first/last blocks, preserved clean middle, exact stable coverage and owners");
#else
    puts("PASS sparse writeback: continuous-range mode preserves clean middle and returns owners");
#endif
}

#ifdef TEST_RESERVE_ROLLBACK
static int fail_reserved_extent;
int __real_ext4_extent_reserve_range(struct ext4_inode_ref *,ext4_lblk_t,uint32_t,
    struct ext4_inode_block_range *);
int __wrap_ext4_extent_reserve_range(struct ext4_inode_ref *ref,ext4_lblk_t block,
    uint32_t count,struct ext4_inode_block_range *range)
{
    int result=__real_ext4_extent_reserve_range(ref,block,count,range);
    if (!result && fail_reserved_extent) {
        fail_reserved_extent=0;
        return KERNEL_ENOSPC;
    }
    return result;
}
#endif

static void truncate_dirty_prefix_case(struct kernel_heap *heap, struct kernel_vfs_mount *mount)
{
    const size_t page = BOAROS_PAGE_SIZE;
    struct kernel_open_file_description *file = NULL;
    int error;
    size_t done;
    assert(!kernel_open_file_create_mode(heap, mount, "/truncate-dirty", 0600, &file, &error) && !error);
    file->open_flags = 2;
    assert(!kernel_vfs_file_acquire_write(&file->file));
    assert(!kernel_vfs_ftruncate(&file->file, page));
    assert(!kernel_vfs_fallocate(&file->file, KERNEL_VFS_FALLOC_KEEP_SIZE, 4*page, page));
    unsigned char *bytes = malloc(4*page), *actual = malloc(4*page);
    assert(bytes && actual);
    memset(bytes, 0x39, 4*page);
    assert(!kernel_vfs_pwrite(&file->file, 0, bytes, 4*page, &done) && done == 4*page);
    struct kernel_vfs_stat stat;
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.size == 4*page && stat.blocks == 5*page/512);

    /* The first shrink stays beyond backing EOF. The retained pages need no
     * foreground writeback, and keep-size preallocation still must go away. */
    watch_sparse_node = kernel_open_file_node(file);
    sparse_spans = sparse_source_bytes = 0;
    assert(!kernel_vfs_ftruncate(&file->file, 2*page));
    assert(!sparse_spans && "aligned journaled shrink must leave the dirty prefix buffered");
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.size == 2*page && stat.blocks == 2*page/512);
    assert(!kernel_open_file_pread(file, 0, actual, 4*page, &done) && done == 2*page &&
        !memcmp(actual, bytes, done));
    assert(!kernel_vfs_ftruncate(&file->file, 2*page));
    assert(!sparse_spans);
#ifdef TEST_RESERVE_ROLLBACK
    /* Abort after real allocation. The delayed reservation and dirty page
     * must remain available to the retry, with no second charge. */
    fail_reserved_extent=1;
    assert(kernel_vfs_fallocate(&file->file, 0, 0, page)==-KERNEL_ENOSPC && !fail_reserved_extent);
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.blocks==2*page/512);
    assert(!kernel_open_file_pread(file,0,actual,2*page,&done) && done==2*page &&
        !memcmp(actual,bytes,done));
#endif
    assert(!kernel_vfs_fallocate(&file->file, 0, 0, page));
    assert(!sparse_source_bytes);
    assert(!kernel_vfs_fallocate(&file->file, 0, 0, page));
    assert(!sparse_source_bytes);
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.blocks==2*page/512);
    sparse_spans = sparse_source_bytes = 0;

    /* A partial EOF still reconciles the surviving part of its boundary page. */
    size_t partial = page + 519;
    assert(!kernel_vfs_ftruncate(&file->file, partial));
    assert(sparse_source_bytes && sparse_source_bytes <= page);
    watch_sparse_node = NULL;
    assert(!kernel_vfs_ftruncate(&file->file, 4*page));
    uint64_t observed = 0;
    assert(!kernel_vfs_sync(&file->file, 0, &observed));
    assert(!kernel_page_cache_invalidate_node(kernel_open_file_page_cache(file), kernel_open_file_node(file)));
    memset(bytes + partial, 0, 4*page - partial);
    assert(!kernel_open_file_pread(file, 0, actual, 4*page, &done) && done == 4*page &&
        !memcmp(actual, bytes, done));
    /* The same logical size may hide a KEEP_SIZE tail or an internal hole. */
    assert(!kernel_vfs_fstat(&file->file, &stat));
    uint64_t before = stat.blocks;
    assert(!kernel_vfs_fallocate(&file->file, 0, 3*page, page));
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.blocks == before + page/512);
    assert(!kernel_vfs_fallocate(&file->file, KERNEL_VFS_FALLOC_KEEP_SIZE, 4*page, page));
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.blocks == before + 2*page/512);
    assert(!kernel_vfs_ftruncate(&file->file, 4*page));
    assert(!kernel_vfs_fstat(&file->file, &stat) && stat.blocks == before + page/512);
    assert(!kernel_open_file_release(&file) && !kernel_vfs_unlink(mount, "/truncate-dirty"));
    free(actual);
    free(bytes);
    puts("PASS journaled shrink preserves the buffered prefix, writes only the partial EOF page and releases tail allocation");
}

static void directory_eof(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    assert(!kernel_vfs_mkdir(mount,"/empty-directory",0700));
    struct kernel_open_file_description *directory=NULL;
    int error; int64_t result;
    assert(!kernel_open_file_create(heap,mount,"/empty-directory",&directory,&error) && !error);
    directory->kind=KERNEL_OPEN_FILE_KIND_DIRECTORY;
    struct kernel_open_file_description *borrowed=directory;
    struct kernel_files local={0};
    assert(!kernel_files_create(&local,heap) && !kernel_files_install_new_owned_at(&local,0,0,&directory));
    unsigned char entries[256];
    struct kernel_vfs_dir_batch batch={.data=entries,.capacity=sizeof(entries),.position=2};
    assert(!kernel_vfs_read_directory(&borrowed->file,&batch,NULL) && batch.position==2 && !batch.used);
    assert(!kernel_files_lseek(&local,0,2,0,&result) && result==2);
    for (unsigned i=0;i<3;i++) {
        assert(!kernel_files_getdents(&local,&mm,0,0x200000,4096,&result) && !result);
        assert(!kernel_files_lseek(&local,0,0,1,&result) && result==2);
    }
    assert(!kernel_files_release(&local));
    puts("PASS directory EOF: valid unchanged VFS cookie and repeated getdents preserve the shared offset");
}

static void borrowed_page_case(struct physical_page_allocator *pages)
{
    struct kernel_task_io_buffer scratch={0},borrowed={0};
    assert(!kernel_task_io_buffer_acquire(&scratch,pages));
    uint64_t retained=scratch.physical_address;
    kernel_task_io_buffer_release(&scratch);
    uint64_t before=physical_page_available(pages),physical;
    assert(!physical_page_allocate(pages,&physical));
    kernel_task_io_buffer_take_page(&borrowed,pages,physical,NULL);
    assert(borrowed.physical_address==physical && !borrowed.retained_scratch);
    kernel_task_io_buffer_release(&borrowed);
    assert(physical_page_available(pages)==before);
    assert(!kernel_task_io_buffer_acquire(&scratch,pages) && scratch.physical_address==retained);
    kernel_task_io_buffer_release(&scratch);
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
}

struct cached_name_walk {
    struct kernel_vfs_path *root;
    unsigned ready,start,done;
    int result;
};

static void *walk_cached_name(void *argument)
{
    struct cached_name_walk *walk=argument;
    struct kernel_vfs_stat stat;
    mm_test_attach(1);
    mm_test_activate_task();
    __atomic_store_n(&walk->ready,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&walk->start,__ATOMIC_ACQUIRE)) sched_yield();
    walk->result=kernel_vfs_stat_at(walk->root,walk->root,"pathname-storage",1,&stat);
    __atomic_store_n(&walk->done,1,__ATOMIC_RELEASE);
    mm_test_finish();
    return NULL;
}

static void cached_name_independent_of_mount_state(struct kernel_heap *heap,
    struct kernel_vfs_mount *mount)
{
    struct cached_name_walk walk={0};
    struct kernel_vfs_stat stat;
    assert(!kernel_vfs_path_root(mount,heap,&walk.root));
    assert(!kernel_vfs_stat_at(walk.root,walk.root,"pathname-storage",1,&stat));
    pthread_t reader;
    assert(!pthread_create(&reader,NULL,walk_cached_name,&walk));
    while (!__atomic_load_n(&walk.ready,__ATOMIC_ACQUIRE)) sched_yield();
    unsigned finished=0;
    {
        KERNEL_TASK_LOCK_SCOPE(state,&kernel_vfs_state_lock);
        __atomic_store_n(&walk.start,1,__ATOMIC_RELEASE);
        struct timespec start,now;
        assert(!clock_gettime(CLOCK_MONOTONIC,&start));
        do {
            finished=__atomic_load_n(&walk.done,__ATOMIC_ACQUIRE);
            if (finished) break;
            sched_yield();
            assert(!clock_gettime(CLOCK_MONOTONIC,&now));
        } while (now.tv_sec-start.tv_sec<2);
    }
    assert(!pthread_join(reader,NULL));
    assert(finished && !walk.result);
    assert(!kernel_vfs_path_release(&walk.root));
    puts("PASS cached name walk finishes while another CPU owns mount state");
}

static void negative_lookup_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_fs_context fs={0};
    struct kernel_vfs_stat stat;
    struct kernel_vfs_file file={0};
    struct kernel_vfs_instance *instance=mount->private_data;
    const char *name="/absent";
    assert(!kernel_fs_context_create(&fs,mount,heap));
    assert(!instance->namespace_parallel);
    assert(kernel_vfs_stat_path(mount,name,1,&stat)==-KERNEL_ENOENT);
    assert(kernel_vfs_statx_fast(&fs,NULL,name,strlen(name),1,&stat,NULL)==-KERNEL_ENOENT);
    assert(kernel_vfs_cached_readlink_error(&fs,name,strlen(name))==-KERNEL_ENOENT);
    assert(kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file)==-KERNEL_ENOENT);
    /* Keep the version-zero miss through the last mutation before wrap. */
    assert(!instance->namespace_seq);
    instance->namespace_seq=UINT32_MAX-1U;
    assert(!kernel_vfs_mkdir(mount,name,0700));
    assert(!instance->namespace_seq);
    assert(kernel_vfs_statx_fast(&fs,NULL,name,strlen(name),1,&stat,NULL)!=-KERNEL_ENOENT);
    assert(!kernel_vfs_stat_path(mount,name,1,&stat));
    name="/absent/leaf";
    assert(kernel_vfs_stat_path(mount,name,1,&stat)==-KERNEL_ENOENT);
    assert(kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file)==-KERNEL_ENOENT);
    /* Reuse a serial prefix lock for the final mutation. mkdir creates a
     * directory without publishing a positive name in the VFS index. */
    {
        KERNEL_LOCK_SCOPE(outer);
        kernel_vfs_mutation_lock(mount,&outer);
        assert(!kernel_vfs_mkdir(mount,name,0700));
    }
    assert(kernel_vfs_statx_fast(&fs,NULL,name,strlen(name),1,&stat,NULL)!=-KERNEL_ENOENT);
    assert(!kernel_vfs_stat_path(mount,name,1,&stat));
    assert(!kernel_vfs_rmdir(mount,name));
    assert(kernel_vfs_stat_path(mount,name,1,&stat)==-KERNEL_ENOENT);
    assert(kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file)==-KERNEL_ENOENT);
    /* An uncached leaf may use its already verified serial namespace prefix.
     * Check repeated attributes and both directions of negative invalidation. */
    const char *probe="/stat-serial";
    assert(!kernel_vfs_create(mount,probe,0644,&file));
    uint64_t ino=kernel_vfs_file_inode(&file);
    assert(!kernel_vfs_close(&file));
    const char *second="/stat-other";
    assert(!kernel_vfs_create(mount,second,0600,&file));
    uint64_t other_ino=kernel_vfs_file_inode(&file);
    assert(!kernel_vfs_close(&file));
    kernel_vfs_drop_caches(instance->heap->page_allocator,2);
    assert(!instance->dentry_cache_count);
    assert(kernel_vfs_statx_fast(&fs,NULL,probe,strlen(probe),1,&stat,NULL)==1 &&
           stat.ino==ino && (stat.mode&0777)==0644 && !instance->dentry_cache_count);
    assert(kernel_vfs_statx_fast(&fs,NULL,second,strlen(second),1,&stat,NULL)==1 &&
           stat.ino==other_ino && !instance->dentry_cache_count);
    /* Only a repeated backend name hit admits a live inode to the bounded
     * dentry cache. Two alternating names must both survive that handoff. */
    for (unsigned i=0;i<2;i++) {
        assert(kernel_vfs_statx_fast(&fs,NULL,probe,strlen(probe),1,&stat,NULL)==1 && stat.ino==ino);
        assert(kernel_vfs_statx_fast(&fs,NULL,second,strlen(second),1,&stat,NULL)==1 && stat.ino==other_ino);
        assert(instance->dentry_cache_count==2);
    }
    assert(!kernel_vfs_open(mount,probe,&file) && !kernel_vfs_file_set_mode(&file,0600));
    assert(!kernel_vfs_ftruncate(&file,123) && !kernel_vfs_close(&file));
    assert(kernel_vfs_statx_fast(&fs,NULL,probe,strlen(probe),1,&stat,NULL)==1 &&
           stat.ino==ino && (stat.mode&0777)==0600 && stat.size==123);
    assert(!kernel_vfs_unlink(mount,second));
    assert(!kernel_vfs_unlink(mount,probe));
    assert(kernel_vfs_statx_fast(&fs,NULL,probe,strlen(probe),1,&stat,NULL)==-KERNEL_ENOENT);
    assert(!kernel_vfs_create(mount,probe,0600,&file) && !kernel_vfs_close(&file));
    kernel_vfs_drop_caches(instance->heap->page_allocator,2);
    assert(kernel_vfs_statx_fast(&fs,NULL,probe,strlen(probe),1,&stat,NULL)==1 &&
           (stat.mode&0777)==0600 && !instance->dentry_cache_count);
    assert(!kernel_vfs_unlink(mount,probe));
    puts("PASS serial stat-only lookup after reclaim, deletion and recreation");
    assert(kernel_vfs_stat_path(mount,name,1,&stat)==-KERNEL_ENOENT);
    assert(!kernel_vfs_start_journal_worker(mount));
    if (instance->namespace_parallel)
        assert(!kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file));
    assert(kernel_vfs_stat_path(mount,name,1,&stat)==-KERNEL_ENOENT);
    assert(kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file)==-KERNEL_ENOENT);
    const char *nested="/absent/leaf/child";
    if (instance->namespace_parallel)
        assert(kernel_vfs_open_cached_fast(&fs,NULL,nested,strlen(nested),4,&file)==-KERNEL_ENOENT);
    assert(kernel_vfs_mkdir(mount,"/absent/",0777)==-KERNEL_EEXIST);
    struct kernel_credentials other={.fsuid=70001,.fsgid=70001};
    const struct kernel_credentials *saved=kernel_credentials_override(&other);
    assert(!kernel_vfs_open_cached_fast(&fs,NULL,nested,strlen(nested),4,&file));
    assert(kernel_vfs_stat_path(mount,nested,1,&stat)==-KERNEL_EACCES);
    assert(!kernel_vfs_statx_fast(&fs,NULL,name,strlen(name),1,&stat,NULL));
    assert(!kernel_vfs_cached_readlink_error(&fs,name,strlen(name)));
    assert(!kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file));
    assert(kernel_vfs_stat_path(mount,name,1,&stat)==-KERNEL_EACCES);
    assert(kernel_credentials_override(saved)==&other);
    struct kernel_vfs_path *root=NULL;
    assert(!kernel_vfs_path_root(mount,heap,&root));
    assert(!kernel_vfs_create(mount,"/other",0600,&file) && !kernel_vfs_close(&file));
    assert(!kernel_vfs_rename_at(root,root,root,"/other",name,0));
    assert(kernel_vfs_open_cached_fast(&fs,NULL,nested,strlen(nested),4,&file)!=-KERNEL_ENOENT);
    assert(kernel_vfs_stat_path(mount,nested,1,&stat)==-KERNEL_ENOTDIR);
    assert(kernel_vfs_open_cached_fast(&fs,NULL,name,strlen(name),4,&file)!=-KERNEL_ENOENT);
    if(file.private_data) assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_stat_path(mount,name,1,&stat));
    assert(!kernel_vfs_unlink(mount,name) && !kernel_vfs_rmdir(mount,"/absent"));
    const char *dirs[]={"/a","/a/b","/a/b/c","/a/b/c/d","/a/b/c/d/e","/a/b/c/d/e/f"};
    for (unsigned i=0;i<6;i++) {
        assert(!kernel_vfs_mkdir(mount,dirs[i],i==4?0700:0755));
        struct kernel_vfs_path *dir=NULL;
        assert(!kernel_vfs_path_resolve(root,root,dirs[i],1,&dir));
        assert(!kernel_vfs_path_release(&dir));
    }
    /* A shorter cached prefix must not hide an unsearchable descendant. */
    assert(kernel_vfs_cached_readlink_error(&fs,dirs[2],strlen(dirs[2]))==-KERNEL_EINVAL);
    assert(kernel_vfs_cached_readlink_error(&fs,dirs[5],strlen(dirs[5]))==-KERNEL_EINVAL);
    saved=kernel_credentials_override(&other);
    assert(kernel_vfs_mkdir(mount,dirs[5],0700)==-KERNEL_EACCES);
    assert(!kernel_vfs_cached_readlink_error(&fs,dirs[5],strlen(dirs[5])));
    char buffer[16];size_t bytes;
    assert(kernel_vfs_readlink_at(root,root,dirs[5],buffer,sizeof(buffer),&bytes)==-KERNEL_EACCES);
    assert(kernel_credentials_override(saved)==&other);
    assert(!kernel_vfs_rmdir(mount,dirs[5]));
    assert(!kernel_vfs_symlink_at(root,root,"target",dirs[5]));
    assert(!kernel_vfs_cached_readlink_error(&fs,dirs[5],strlen(dirs[5])));
    assert(!kernel_vfs_readlink_at(root,root,dirs[5],buffer,sizeof(buffer),&bytes));
    assert(bytes==6 && !memcmp(buffer,"target",bytes));
    assert(!kernel_vfs_unlink(mount,dirs[5]));
    for (unsigned i=5;i;i--) assert(!kernel_vfs_rmdir(mount,dirs[i-1]));
    assert(!kernel_vfs_path_release(&root) && !kernel_fs_context_release(&fs));
    puts("PASS serial and per-directory negative lookup, mode transition, permissions and rename");
}

static void cached_stat_parent_case(struct kernel_fs_context *fs)
{
    KERNEL_FS_PATHS(paths,fs);
    struct kernel_vfs_path *dir=NULL;
    struct kernel_vfs_file file={0};
    struct kernel_vfs_stat st;
    const char *hit="/anchor/leaf",*miss="/anchor/leaf-log";
    assert(!kernel_vfs_mkdir_at(paths.root,paths.root,"anchor",0755,0));
    assert(!kernel_vfs_path_resolve(paths.root,paths.root,"anchor",1,&dir));
    assert(!kernel_vfs_create_at(dir,paths.root,"leaf",0600,&file,0));
    uint64_t ino=kernel_vfs_file_inode(&file);
    assert(!kernel_vfs_close(&file));
    assert(kernel_vfs_stat_at(paths.root,paths.root,miss,1,&st)==-KERNEL_ENOENT);
    for (unsigned i=0;i<2;i++) {
        assert(kernel_vfs_statx_fast(fs,NULL,hit,strlen(hit),1,&st,NULL)==1 && st.ino==ino);
        assert(kernel_vfs_statx_fast(fs,NULL,miss,strlen(miss),1,&st,NULL)==-KERNEL_ENOENT);
    }
    /* A second component followed by separators can still be a directory.
     * Do not reuse its end after a cached prefix has already consumed it. */
    const char *deep="/anchor//sub///nested";
    assert(!kernel_vfs_mkdir_at(dir,paths.root,"sub",0755,0));
    assert(!kernel_vfs_create_at(dir,paths.root,"sub/nested",0600,&file,0));
    for (unsigned i=0;i<2;i++)
        assert(kernel_vfs_statx_fast(fs,NULL,deep,strlen(deep),1,&st,NULL)==1 &&
               st.ino==kernel_vfs_file_inode(&file));
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_unlink_at(dir,paths.root,"sub/nested",0));
    assert(!kernel_vfs_unlink_at(dir,paths.root,"sub",1));
    /* The directory hint grants no permission and cannot follow a rename
     * to the old path. A live dirfd continues to refer to the moved directory. */
    assert(!kernel_vfs_path_set_mode(dir,0700));
    struct kernel_credentials other={.fsuid=70001,.fsgid=70001};
    const struct kernel_credentials *saved=kernel_credentials_override(&other);
    assert(kernel_vfs_stat_at(paths.root,paths.root,hit,1,&st)==-KERNEL_EACCES);
    assert(!kernel_vfs_statx_fast(fs,NULL,hit,strlen(hit),1,&st,NULL));
    assert(!kernel_vfs_statx_fast(fs,NULL,miss,strlen(miss),1,&st,NULL));
    assert(kernel_credentials_override(saved)==&other);
    assert(!kernel_vfs_create_at(dir,paths.root,"leaf-log",0600,&file,0));
    assert(kernel_vfs_statx_fast(fs,NULL,miss,strlen(miss),1,&st,NULL)==1 &&
           st.ino==kernel_vfs_file_inode(&file));
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_rename_at(paths.root,paths.root,paths.root,"anchor","moved",0));
    assert(kernel_vfs_statx_fast(fs,NULL,hit,strlen(hit),1,&st,NULL)!=1);
    assert(kernel_vfs_statx_fast(fs,NULL,"moved//leaf",11,1,&st,NULL)==1 && st.ino==ino);
    assert(kernel_vfs_statx_fast(fs,dir,"leaf",4,1,&st,NULL)==1 && st.ino==ino);
    assert(!kernel_vfs_unlink_at(dir,paths.root,"leaf-log",0));
    assert(!kernel_vfs_unlink_at(dir,paths.root,"leaf",0));
    assert(!kernel_vfs_path_release(&dir));
    assert(!kernel_vfs_unlink_at(paths.root,paths.root,"moved",1));
}

static void cached_stat_mount_case(struct kernel_heap *heap,struct kernel_fs_context *fs)
{
    KERNEL_FS_PATHS(paths,fs);
    const char *name="/stat-view/entry";
    struct kernel_vfs_path *point=NULL,*view=NULL;
    struct kernel_vfs_mount *mounted=NULL;
    struct kernel_vfs_file file={0};
    struct kernel_vfs_stat st;
    struct kernel_vfs_statx_extra extra={.request=KERNEL_VFS_STATX_MNT_ID};
    assert(!kernel_vfs_mkdir_at(paths.root,paths.root,"/stat-view",0755,0));
    assert(!kernel_vfs_path_resolve(paths.root,paths.root,"/stat-view",1,&point));
    assert(!kernel_tmpfs_create(heap,0,NULL,&mounted));
    assert(!kernel_vfs_mount_attach(mounted,point) && !kernel_vfs_path_release(&point));
    assert(!kernel_vfs_path_resolve(paths.root,paths.root,"/stat-view",1,&view));
    assert(!kernel_vfs_create_at(view,paths.root,"entry",0600,&file,0));
    uint64_t ino=kernel_vfs_file_inode(&file);
    assert(kernel_vfs_statx_fast(fs,NULL,name,strlen(name),1,&st,&extra)==1 &&
           st.ino==ino && !st.size && extra.mount_id==mounted->id);
    assert(!kernel_vfs_ftruncate(&file,1234));
    assert(kernel_vfs_statx_fast(fs,view,"entry",5,1,&st,NULL)==1 && st.size==1234);
    assert(!kernel_vfs_close(&file));

    assert(!kernel_vfs_symlink(mounted,"entry","/relative"));
    assert(!kernel_vfs_symlink(mounted,name,"/absolute"));
    assert(!kernel_vfs_symlink(mounted,"relative","/chain"));
    assert(!kernel_vfs_stat_at(view,paths.root,"chain",1,&st) && st.ino==ino);
    assert(!kernel_vfs_stat_at(view,paths.root,"absolute",1,&st) && st.ino==ino);
    assert(kernel_vfs_statx_fast(fs,view,"absolute",8,1,&st,&extra)==1 &&
           st.ino==ino && extra.mount_id==mounted->id);
    const char *link="/stat-view/absolute";
    assert(kernel_vfs_statx_fast(fs,NULL,link,strlen(link),1,&st,&extra)==1 &&
           st.ino==ino && extra.mount_id==mounted->id);
    assert(kernel_vfs_statx_fast(fs,view,"relative",8,1,&st,NULL)==1 && st.ino==ino);
    assert(kernel_vfs_statx_fast(fs,view,"relative",8,0,&st,NULL)==1 &&
           (st.mode & KERNEL_VFS_S_IFMT)==KERNEL_VFS_S_IFLNK);
    assert(!kernel_vfs_statx_fast(fs,view,"chain",5,1,&st,NULL));
    mounted->nosymfollow=1;
    assert(!kernel_vfs_statx_fast(fs,view,"relative",8,1,&st,NULL));
    assert(kernel_vfs_stat_at(view,paths.root,"relative",1,&st)==-KERNEL_ELOOP);
    mounted->nosymfollow=0;

    /* Non-owners can query an unreadable file in a searchable directory.
     * A named ACL denial overrides matching group and other search bits. */
    struct kernel_credentials other={.fsuid=70001,.fsgid=70001};
    const struct kernel_credentials *saved=kernel_credentials_override(&other);
    assert(!kernel_vfs_stat_at(paths.root,paths.root,name,1,&st));
    assert(kernel_vfs_statx_fast(fs,NULL,name,strlen(name),1,&st,NULL)==1 && st.ino==ino);
    assert(kernel_credentials_override(saved)==&other);
    struct {uint32_t version;struct kernel_acl_entry entries[5];} acl={
        2,{{1,7,UINT32_MAX},{2,0,70001},{4,5,UINT32_MAX},{16,5,UINT32_MAX},{32,5,UINT32_MAX}}};
    assert(!kernel_vfs_path_xattr(view,KERNEL_XATTR_SET,KERNEL_ACL_ACCESS,&acl,sizeof(acl),0));
    saved=kernel_credentials_override(&other);
    assert(!kernel_vfs_statx_fast(fs,NULL,name,strlen(name),1,&st,NULL));
    assert(!kernel_vfs_statx_fast(fs,NULL,link,strlen(link),1,&st,NULL));
    assert(kernel_vfs_stat_at(paths.root,paths.root,name,1,&st)==-KERNEL_EACCES);
    assert(kernel_credentials_override(saved)==&other);
    /* Linux acl_permission_check consults the ACL only with nonzero group
     * bits. With a zero mask this nonmember gets the other search bit. */
    acl.entries[3].perm=0;
    assert(!kernel_vfs_path_xattr(view,KERNEL_XATTR_SET,KERNEL_ACL_ACCESS,&acl,sizeof(acl),0));
    saved=kernel_credentials_override(&other);
    assert(!kernel_vfs_stat_at(paths.root,paths.root,name,1,&st) && st.ino==ino);
    assert(kernel_vfs_statx_fast(fs,NULL,name,strlen(name),1,&st,NULL)==1 && st.ino==ino);
    assert(kernel_credentials_override(saved)==&other);
    assert(!kernel_vfs_path_xattr(view,KERNEL_XATTR_REMOVE,KERNEL_ACL_ACCESS,NULL,0,0));
    assert(!kernel_vfs_unlink(mounted,"/entry"));
    assert(kernel_vfs_statx_fast(fs,NULL,link,strlen(link),1,&st,NULL)!=1);
    assert(kernel_vfs_stat_at(paths.root,paths.root,name,1,&st)==-KERNEL_ENOENT);
    assert(kernel_vfs_statx_fast(fs,NULL,name,strlen(name),1,&st,NULL)==-KERNEL_ENOENT);
    assert(!kernel_vfs_create_at(view,paths.root,"entry",0644,&file,0));
    assert(kernel_vfs_statx_fast(fs,NULL,name,strlen(name),1,&st,NULL)==1 &&
           st.ino!=ino && st.ino==kernel_vfs_file_inode(&file));
    assert(kernel_vfs_statx_fast(fs,view,"relative",8,1,&st,NULL)==1 &&
           st.ino==kernel_vfs_file_inode(&file));
    /* An exchange with unequal names must replace both lookup hints. A
     * previously missing longer name must not match its existing prefix. */
    uint64_t old_ino=kernel_vfs_file_inode(&file);
    struct kernel_vfs_file sibling={0};
    const char *other_name="entry-longer";
    assert(kernel_vfs_stat_at(view,paths.root,other_name,1,&st)==-KERNEL_ENOENT);
    assert(kernel_vfs_statx_fast(fs,view,other_name,strlen(other_name),1,&st,NULL)==-KERNEL_ENOENT);
    assert(!kernel_vfs_create_at(view,paths.root,other_name,0600,&sibling,0));
    assert(kernel_vfs_statx_fast(fs,view,other_name,strlen(other_name),1,&st,NULL)==1 &&
           st.ino==kernel_vfs_file_inode(&sibling));
    assert(!kernel_vfs_rename_at(view,view,paths.root,"entry",other_name,2U));
    assert(kernel_vfs_statx_fast(fs,view,"entry",5,1,&st,NULL)==1 &&
           st.ino==kernel_vfs_file_inode(&sibling));
    assert(kernel_vfs_statx_fast(fs,NULL,link,strlen(link),1,&st,NULL)==1 &&
           st.ino==kernel_vfs_file_inode(&sibling));
    assert(kernel_vfs_statx_fast(fs,view,other_name,strlen(other_name),1,&st,NULL)==1 &&
           st.ino==old_ino);
    assert(!kernel_vfs_close(&sibling));
    assert(!kernel_vfs_unlink(mounted,"/relative"));
    assert(!kernel_vfs_unlink(mounted,"/absolute"));
    assert(!kernel_vfs_unlink(mounted,"/chain"));
    assert(!kernel_vfs_close(&file));
    assert(!kernel_vfs_path_release(&view) && !kernel_vfs_mount_prepare_detach(mounted,NULL));
    assert(!kernel_vfs_mount_detach(mounted,NULL) && !kernel_vfs_unmount(mounted));
    assert(kernel_vfs_stat_at(paths.root,paths.root,name,1,&st)==-KERNEL_ENOENT);
    assert(!kernel_vfs_rmdir(paths.root->file.mount,"/stat-view"));
}

static void pathname_storage_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};struct kernel_fs_context directory={0};
    struct kernel_vfs_file file={0};int64_t result;size_t copied;
    assert(!kernel_files_create(&local,heap) && !kernel_fs_context_create(&directory,mount,heap));
    assert(!kernel_vfs_create(mount,"/pathname-storage",0600,&file) && !kernel_vfs_close(&file));
    assert(!kernel_copy_to_user(&mm,0x100000,"/pathname-storage",18,&copied) && copied==18);
    struct kernel_vfs_stat expected;struct statx query;
    assert(!kernel_vfs_stat_path(mount,"/pathname-storage",1,&expected));
    memset(&query,0xa5,sizeof(query));
    assert(sizeof(query)==256 && !kernel_copy_to_user(&mm,0x200000,&query,sizeof(query),&copied));
    /* Warm the actual inode and the task's existing scratch owner first. */
    assert(!kernel_files_statx(&local,&directory,&mm,-100,0x100000,0,0x7ff,0x200000,&result) && !result);
    assert(!kernel_copy_from_user(&mm,&query,0x200000,sizeof(query),&copied) && copied==sizeof(query));
    assert((query.stx_mask & STATX_BASIC_STATS)==STATX_BASIC_STATS &&
        (query.stx_mask & STATX_MNT_ID) && query.stx_mnt_id && query.stx_mode==expected.mode &&
        query.stx_uid==expected.uid && query.stx_gid==expected.gid && query.stx_nlink==expected.nlink &&
        query.stx_ino==expected.ino && query.stx_size==expected.size && query.stx_blocks==expected.blocks &&
        query.stx_blksize==expected.blksize && query.stx_atime.tv_sec==expected.atime.seconds &&
        query.stx_atime.tv_nsec==expected.atime.nanoseconds && query.stx_mtime.tv_sec==expected.mtime.seconds &&
        query.stx_ctime.tv_sec==expected.ctime.seconds && !query.stx_btime.tv_sec && !query.stx_btime.tv_nsec);
    for (size_t i=offsetof(struct statx, stx_mnt_id)+sizeof(query.stx_mnt_id);i<sizeof(query);i++)
        assert(!((unsigned char *)&query)[i]);
    cached_name_independent_of_mount_state(heap,mount);
    directory_scratch_fail=1;
    assert(!kernel_files_fstatat(&local,&directory,&mm,-100,0x100000,0x200000,0,&result) && !result);
    directory_scratch_fail=0;
    path_snapshot_watch=1;path_snapshot_allocations=0;
    for (unsigned i=0;i<16;i++) {
        assert(!kernel_files_statx(&local,&directory,&mm,-100,0x100000,0,0x7ff,0x200000,&result) && !result);
        assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,0,0,&result) && result>=0);
        int64_t fd=result;
        assert(!kernel_files_lseek(&local,fd,0,1,&result) && !result);
        assert(!kernel_files_lseek(&local,fd,7,0,&result) && result==7);
        assert(!kernel_files_close(&local,fd,&result) && !result);
        assert(!kernel_task_current()->io_buffer);
    }
    assert(!kernel_files_statx(&local,&directory,&mm,-100,0x300000,0,0x7ff,0x200000,&result) && result==-KERNEL_EFAULT);
    assert(!kernel_copy_to_user(&mm,0x100000,"/pathname-missing",18,&copied));
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,0,0,&result) && result==-KERNEL_ENOENT);
    char *long_path=malloc(KERNEL_FS_PATH_MAX);assert(long_path);memset(long_path,'x',KERNEL_FS_PATH_MAX);
    assert(!kernel_copy_to_user(&mm,0x100000,long_path,KERNEL_FS_PATH_MAX,&copied));free(long_path);
    assert(!kernel_files_statx(&local,&directory,&mm,-100,0x100000,0,0x7ff,0x200000,&result) && result==-KERNEL_ENAMETOOLONG);
    path_snapshot_watch=0;
    printf("pathname snapshots: full-size allocations=%u\n",path_snapshot_allocations);
    assert(!path_snapshot_allocations && !kernel_task_current()->io_buffer);
    assert(!kernel_vfs_mkdir(mount,"/prefix-observation",0700));
    assert(!kernel_vfs_mkdir(mount,"/prefix-observation/sub",0700));
    static const char nested[] = "/prefix-observation/sub/leaf";
    assert(!kernel_copy_to_user(&mm,0x100000,nested,sizeof(nested),&copied) && copied==sizeof(nested));
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,0,0,&result) && result==-KERNEL_ENOENT);
    /* A cached prefix and a known miss still require a searchable ancestor
     * and write permission on the final directory. The last recycled open
     * above left its file position at seven. */
    const unsigned create=O_WRONLY|O_CREAT|O_EXCL;
    struct kernel_open_file_description *cached=local.record->cached_description;
    assert(cached && !local.record->next_fd);
    /* A bad pathname fails after reservation and taking recycled storage. */
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x300000,create,0600,&result) && result==-KERNEL_EFAULT);
    assert(local.record->cached_description==cached && !local.record->next_fd);
    uint32_t limit=local.nofile_limit;
    local.nofile_limit=0;
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,create,0600,&result) && result==-KERNEL_EMFILE);
    assert(local.record->cached_description==cached && !local.record->next_fd);
    local.nofile_limit=limit;
    struct kernel_credentials other={.fsuid=70001,.fsgid=70001};
    const struct kernel_credentials *saved=kernel_credentials_override(&other);
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,create,0600,&result) && result==-KERNEL_EACCES);
    assert(kernel_credentials_override(saved)==&other);
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,create,0600,&result) && result>=0);
    int64_t created=result;
    assert(!created && local.record->slots[created].description==cached);
    assert(!kernel_files_lseek(&local,created,0,SEEK_CUR,&result) && !result);
    int64_t alias;
    assert(!kernel_files_dup(&local,created,&alias) && alias==1);
    assert(!kernel_files_close(&local,created,&result) && !result);
    assert(local.record->cached_description!=cached && local.record->slots[alias].description==cached);
    assert(!kernel_files_close(&local,alias,&result) && !result);
    assert(local.record->cached_description==cached);
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,create,0600,&result) && result==-KERNEL_EEXIST);
    saved=kernel_credentials_override(&other);
    assert(kernel_vfs_unlink(mount,nested)==-KERNEL_EACCES);
    assert(kernel_credentials_override(saved)==&other);
    assert(kernel_vfs_unlink(mount,"/prefix-observation/sub/leaf/")==-KERNEL_ENOTDIR);
    /* Hold the only reusable path storage in an unrelated open. The
     * nested ext4 leaf still has a name entry, but needs a new path. */
    struct kernel_vfs_instance *instance=mount->private_data;
    struct kernel_vfs_file spare_owner={0};
    if (instance->ops->access_cached && !instance->namespace_parallel) {
        assert(!kernel_vfs_open(mount,"/pathname-storage",&spare_owner));
        assert(!instance->idle_path);
    }
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,0,0,&result) && result>=0);
    /* Both the terminating NUL and a null pointer select the fd. Unknown
     * flags take precedence over even a closed nonnegative descriptor. */
    int64_t fd=result;
    uint64_t empty=0x100000+sizeof(nested)-1, valid=KERNEL_FILES_AT_EMPTY_PATH, bad=valid|0x80000U;
    assert(!kernel_files_fstatat(&local,&directory,&mm,fd,empty,0x200000,valid,&result) && !result);
    assert(!kernel_files_statx(&local,&directory,&mm,fd,empty,valid,0x7ff,0x200000,&result) && !result);
    assert(!kernel_files_fstatat(&local,&directory,&mm,fd,empty,0x200000,bad,&result) && result==-KERNEL_EINVAL);
    assert(!kernel_files_statx(&local,&directory,&mm,fd,empty,bad,0x7ff,0x200000,&result) && result==-KERNEL_EINVAL);
    assert(!kernel_files_close(&local,fd,&result) && !result);
    assert(!kernel_files_fstatat(&local,&directory,&mm,fd,0,0x200000,bad,&result) && result==-KERNEL_EINVAL);
    assert(!kernel_files_statx(&local,&directory,&mm,fd,0,bad,0x7ff,0x200000,&result) && result==-KERNEL_EINVAL);
    assert(!kernel_files_fstatat(&local,&directory,&mm,fd,0,0x200000,valid,&result) && result==-KERNEL_EBADF);
    assert(!kernel_files_statx(&local,&directory,&mm,fd,0,valid,0x7ff,0x200000,&result) && result==-KERNEL_EBADF);
    if (spare_owner.private_data) assert(!kernel_vfs_close(&spare_owner));
    assert(!kernel_vfs_unlink(mount,nested));
    assert(!kernel_files_openat(&local,&directory,&mm,-100,0x100000,0,0,&result) && result==-KERNEL_ENOENT);
    assert(!kernel_vfs_rmdir(mount,"/prefix-observation/sub"));
    assert(!kernel_vfs_rmdir(mount,"/prefix-observation"));
    cached_stat_parent_case(&directory);
    cached_stat_mount_case(heap,&directory);
    assert(!kernel_files_release(&local) && !kernel_fs_context_release(&directory));
    assert(!kernel_vfs_unlink(mount,"/pathname-storage"));
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
    puts("PASS pathname storage: repeated stat/open, miss and later publication, input fault, long name and scratch release");
}

#include "namespace_cases.h"
#include "block_file_cases.h"
#ifdef LOOP_IO_CASES
#include "loop_cases.h"
#endif
#ifdef TCP_IO_CASES
#include "tcp_usercopy_cases.h"
#endif
#include "splice_resident_cases.h"
struct vmsplice_call {struct kernel_files *files;int64_t result;unsigned done;};
static void *vmsplice_blocked_call(void *argument)
{
    struct vmsplice_call *call=argument;mm_test_attach(1);mm_test_bind(&mm);mm_test_bind_files(call->files);mm_test_context=context;
    assert(!kernel_files_vmsplice(call->files,&mm,1,0x200000,1,0,&call->result));
    __atomic_store_n(&call->done,1,__ATOMIC_RELEASE);mm_test_finish();return NULL;
}
static void transfer_cases(struct kernel_heap *heap,struct kernel_vfs_mount *mount)
{
    struct kernel_files local={0};struct kernel_pipe *pipe=NULL;
    struct kernel_open_file_description *reader=NULL,*writer=NULL,*target=NULL;
    assert(!kernel_files_create(&local,heap) && !kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_READ,0,&reader) &&
        !kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_WRITE,KERNEL_FILES_O_NONBLOCK,&writer));
    assert(!kernel_files_install_new_owned_at(&local,0,0,&reader) && !kernel_files_install_new_owned_at(&local,1,0,&writer));
    assert(kernel_pipe_capacity(pipe,1031,BOAROS_PAGE_SIZE)==BOAROS_PAGE_SIZE);
    unsigned char *fill=malloc(BOAROS_PAGE_SIZE);assert(fill);memset(fill,0x58,BOAROS_PAGE_SIZE);
    struct kernel_pipe_result written;assert(!kernel_pipe_write_buffer(pipe,fill,BOAROS_PAGE_SIZE,1,&written) && written.bytes==BOAROS_PAGE_SIZE);
    size_t copied;assert(!kernel_copy_to_user(&mm,0x100000,"V",1,&copied) && copied==1);
    struct kernel_uaccess_iovec iov={0x100000,1};assert(!kernel_copy_to_user(&mm,0x200000,&iov,sizeof(iov),&copied) && copied==sizeof(iov));
    int64_t result;assert(!kernel_files_vmsplice(&local,&mm,1,0x200000,1,2,&result) && result==-KERNEL_EAGAIN);
    vmsplice_wait_queue=&pipe->write_queue;vmsplice_wait_registered=0;
    struct vmsplice_call call={.files=&local};pthread_t worker;assert(!pthread_create(&worker,NULL,vmsplice_blocked_call,&call));
    while (!__atomic_load_n(&vmsplice_wait_registered,__ATOMIC_ACQUIRE) && !__atomic_load_n(&call.done,__ATOMIC_ACQUIRE))sched_yield();
    assert(vmsplice_wait_registered && "FD NONBLOCK does not replace vmsplice flags");
    assert(!kernel_files_read(&local,&mm,0,0x200000,BOAROS_PAGE_SIZE,&result) && result==BOAROS_PAGE_SIZE);
    assert(!pthread_join(worker,NULL) && call.result==1);vmsplice_wait_queue=NULL;
    assert(!kernel_files_read(&local,&mm,0,0x200000,1,&result) && result==1 &&
        !kernel_copy_from_user(&mm,fill,0x200000,1,&copied) && copied==1 && fill[0]=='V');
    int error;assert(!kernel_open_file_create_mode(heap,mount,"/splice-sync",0600,&target,&error) && !error);
    target->open_flags=2|KERNEL_FILES_O_SYNC;assert(!kernel_vfs_file_acquire_write(&target->file));
    struct kernel_open_file_description *slot=target;assert(!kernel_files_install_new_owned_at(&local,2,0,&slot));
    assert(!kernel_files_lseek(&local,2,1,0,&result) && result==1);
    assert(!kernel_pipe_write_buffer(pipe,"sync",4,1,&written) && written.bytes==4);
    write_sync_file=&target->file;write_sync_calls=0;write_sync_fail=1;
    assert(!kernel_files_splice(&local,&mm,0,0,2,0,4,0,&result) && result==-KERNEL_EIO && pipe->bytes==4 && target->offset==1);
    assert(write_sync_calls==1 && write_sync_start==1 && write_sync_end==5 && !write_sync_data);
    unsigned char actual[4];assert(!kernel_open_file_pread(target,1,actual,4,&copied) && copied==4 && !memcmp(actual,"sync",4));
    write_sync_fail=0;write_sync_calls=0;
    assert(!kernel_files_splice(&local,&mm,0,0,2,0,4,0,&result) && result==4 && !pipe->bytes && target->offset==5 && write_sync_calls==1);
    write_sync_file=NULL;assert(!kernel_files_release(&local));free(fill);
    splice_resident_case(heap,mount);sendfile_pipe_case(heap,mount);cached_copy_case(heap,mount);
    puts("PASS transfer core: vmsplice flags override FD blocking, one-time iovec import, sync EIO retains pipe/position and accepted file data; sendfile/copy reuse");
}
struct advice_close_call { struct kernel_files *files; int64_t result; };
static void *advice_close_thread(void *argument)
{
    struct advice_close_call *call=argument;
    mm_test_attach(1);mm_test_bind(&mm);mm_test_bind_files(call->files);mm_test_context=context;
    assert(!kernel_files_close(call->files,0,&call->result));
    mm_test_finish();return NULL;
}
static void file_advice_case(struct kernel_heap *heap,struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache)
{
    struct kernel_files local={0};struct kernel_open_file_description *file=NULL,*other=NULL;
    int error;int64_t result;size_t written,copied;
    assert(!kernel_files_create(&local,heap) &&
        !kernel_open_file_create_mode(heap,mount,"/advice",0600,&file,&error) && !error);
    file->open_flags=2;assert(!kernel_vfs_file_acquire_write(&file->file));
    unsigned char *bytes=malloc(20*BOAROS_PAGE_SIZE+123);assert(bytes);
    memset(bytes,0x5a,20*BOAROS_PAGE_SIZE+123);
    assert(!kernel_vfs_pwrite(&file->file,0,bytes,20*BOAROS_PAGE_SIZE+123,&written) && written==20*BOAROS_PAGE_SIZE+123);
    assert(!kernel_open_file_sync_range(file,0,UINT64_MAX));
    struct kernel_open_file_description *slot=file;
    assert(!kernel_files_install_new_owned_at(&local,0,0,&slot));
    assert(!kernel_open_file_create(heap,mount,"/advice",&other,&error) && !error);
    struct kernel_page_cache_read_page pin={0};
    assert(!kernel_page_cache_get_batch(cache,&file->file,1,&pin,1,0));
    assert(!kernel_files_advise(&local,0,BOAROS_PAGE_SIZE,BOAROS_PAGE_SIZE,4,0,&result) && !result &&
        kernel_page_cache_resident(cache,&file->file,1));
    kernel_page_cache_put_batch(cache,&pin,1);
    assert(!kernel_files_advise(&local,0,BOAROS_PAGE_SIZE+1,2*BOAROS_PAGE_SIZE-1,4,0,&result) && !result &&
        kernel_page_cache_resident(cache,&file->file,1) && !kernel_page_cache_resident(cache,&file->file,2) &&
        kernel_page_cache_resident(cache,&file->file,3));
    assert(!kernel_files_advise(&local,0,20*BOAROS_PAGE_SIZE,124,4,0,&result) && !result &&
        kernel_page_cache_resident(cache,&file->file,20));
    assert(!kernel_files_advise(&local,0,20*BOAROS_PAGE_SIZE,123,4,0,&result) && !result &&
        !kernel_page_cache_resident(cache,&file->file,20));
    assert(!kernel_files_advise(&local,0,0,0,4,0,&result) && !result);
    assert(!kernel_page_cache_get_batch(cache,&file->file,0,&pin,1,0));
    struct kernel_page_cache_read_page second={0};assert(!kernel_page_cache_get_batch(cache,&file->file,1,&second,1,0));
    (void)kernel_page_cache_reclaim(cache,UINT64_MAX); /* Clear reference bits, both actual readers remain pinned. */
    kernel_page_cache_put_batch(cache,&pin,1);kernel_page_cache_put_batch(cache,&second,1);
    struct kernel_page_cache_statistics before,after;
    kernel_page_cache_get_statistics(cache,&before);
    assert(!kernel_files_pread(&local,&mm,0,0x200000,1,0,&result) && result==1);
    assert(!kernel_files_advise(&local,0,0,0,5,0,&result) && !result);
    assert(!kernel_files_pread(&local,&mm,0,0x200000,1,BOAROS_PAGE_SIZE,&result) && result==1);
    kernel_page_cache_get_statistics(cache,&after);assert(after.hits==before.hits+2);
    assert(kernel_page_cache_reclaim(cache,1)==1 && kernel_page_cache_resident(cache,&file->file,0) &&
        !kernel_page_cache_resident(cache,&file->file,1));
    assert(file->read_advice==KERNEL_READ_NOREUSE && !other->read_advice);
    assert(!kernel_files_advise(&local,0,0,0,0,0,&result) && !result && !file->read_advice);
    assert(!kernel_files_advise(&local,0,0,0,2,0,&result) && !result);
    assert(!kernel_files_advise(&local,0,0,0,1,0,&result) && !result);
    assert((file->read_advice&(KERNEL_READ_RANDOM|KERNEL_READ_SEQUENTIAL))==(KERNEL_READ_RANDOM|KERNEL_READ_SEQUENTIAL));
    assert(!kernel_files_advise(&local,0,0,0,2,0,&result) && !result && !(file->read_advice&KERNEL_READ_RANDOM));
    assert(!kernel_files_advise(&local,0,0,0,4,0,&result) && !result && !kernel_page_cache_resident(cache,&file->file,0));
    assert(!kernel_files_ftruncate(&local,0,80*BOAROS_PAGE_SIZE,&result) && !result &&
        !kernel_open_file_sync_range(file,0,UINT64_MAX));
    assert(!kernel_page_cache_start_worker(cache));
    assert(!kernel_files_advise(&local,0,0,0,1,0,&result) && !result);
    kernel_page_cache_get_statistics(cache,&before);
    assert(!kernel_open_file_pread(file,0,bytes,BOAROS_PAGE_SIZE,&copied) && copied==BOAROS_PAGE_SIZE);
    assert(!kernel_open_file_pread(file,BOAROS_PAGE_SIZE,bytes,BOAROS_PAGE_SIZE,&copied) && copied==BOAROS_PAGE_SIZE);
    kernel_page_cache_get_statistics(cache,&after);assert(after.readahead_queued==before.readahead_queued);
    assert(!kernel_files_advise(&local,0,0,0,2,0,&result) && !result);
    assert(!kernel_open_file_pread(file,8*BOAROS_PAGE_SIZE,bytes,BOAROS_PAGE_SIZE,&copied) && copied==BOAROS_PAGE_SIZE);
    assert(!kernel_open_file_pread(file,9*BOAROS_PAGE_SIZE,bytes,BOAROS_PAGE_SIZE,&copied) && copied==BOAROS_PAGE_SIZE);
    unsigned batch=BOAROS_PAGE_CACHE_READAHEAD_PAGES<16384U/BOAROS_PAGE_SIZE?
        BOAROS_PAGE_CACHE_READAHEAD_PAGES:16384U/BOAROS_PAGE_SIZE;
    uint64_t next=10;
    for (;;) {
        do { kernel_page_cache_get_statistics(cache,&after);sched_yield(); }
        while (after.readahead_completed<after.readahead_queued);
        if (file->readahead_pages==2*BOAROS_PAGE_CACHE_READAHEAD_PAGES) break;
        assert(!kernel_open_file_pread(file,next*BOAROS_PAGE_SIZE,bytes,batch*BOAROS_PAGE_SIZE,&copied) && copied==batch*BOAROS_PAGE_SIZE);
        next+=batch;batch*=2;
    }
    assert(!kernel_files_advise(&local,0,0,0,1,0,&result) && !result);
    assert(!kernel_files_advise(&local,0,0,0,4,0,&result) && !result);
    kernel_page_cache_get_statistics(cache,&before);
    __atomic_store_n(&pause_access,1,__ATOMIC_RELEASE);access_entered=resume_access=0;
    assert(!kernel_files_advise(&local,0,0,4*BOAROS_PAGE_SIZE,3,0,&result) && !result);
    while (!__atomic_load_n(&access_entered,__ATOMIC_ACQUIRE)) sched_yield();
    advice_closing_lock=&kernel_open_file_node(file)->io_lock;advice_close_waiting=0;
    struct advice_close_call close_call={.files=&local};pthread_t closer;
    assert(!pthread_create(&closer,NULL,advice_close_thread,&close_call));
    while (!__atomic_load_n(&advice_close_waiting,__ATOMIC_ACQUIRE)) sched_yield();
    __atomic_store_n(&resume_access,1,__ATOMIC_RELEASE);
    assert(!pthread_join(closer,NULL) && !close_call.result);advice_closing_lock=NULL;
    for (;;) { kernel_page_cache_get_statistics(cache,&after);if(after.readahead_completed>before.readahead_completed)break;sched_yield(); }
    assert(after.readahead_loaded>=4 && kernel_page_cache_resident(cache,&other->file,3));
    assert(!kernel_open_file_pread(other,0,bytes,8,&copied) && copied==8 && bytes[0]==0x5a);
    kernel_page_cache_stop_worker(cache);
    assert(!kernel_open_file_release(&other) && !kernel_files_release(&local) && !kernel_vfs_unlink(mount,"/advice"));
    free(bytes);
    puts("PASS file advice: scoped eviction skips readers, NOREUSE preserves hit counts without promotion, RANDOM suppression, doubled SEQUENTIAL windows, independent opens and queued close owners");
}
#include "file_io_directory_cases.c"

static void range_writeback_error_case(struct kernel_heap *heap, struct kernel_vfs_mount *mount,
    struct kernel_page_cache *cache)
{
    int error;
    size_t written;
    struct kernel_open_file_description *file = NULL, *other = NULL;
    assert(!kernel_open_file_create_mode(heap, mount, "/range-writeback", 0600, &file, &error) && !error);
    assert(!kernel_open_file_create(heap, mount, "/range-writeback", &other, &error) && !error);
    file->open_flags = 2;
    assert(!kernel_vfs_file_acquire_write(&file->file));
    assert(!kernel_vfs_pwrite(&file->file, 0, "range", 5, &written) && written == 5);
    assert(!kernel_page_cache_start_worker(cache));
    __atomic_store_n(&fail_range_node, kernel_open_file_node(file), __ATOMIC_RELEASE);
    __atomic_store_n(&fail_range_writeback, 1, __ATOMIC_RELEASE);
    uint64_t length = BOAROS_PAGE_SIZE;
    assert(!kernel_vfs_sync_file_range(&file->file, 0, length, KERNEL_SYNC_FILE_RANGE_WRITE,
        &file->observed_writeback_error));
    assert(kernel_vfs_sync_file_range(&file->file, 0, length, KERNEL_SYNC_FILE_RANGE_WAIT_AFTER,
        &file->observed_writeback_error) == -KERNEL_EIO);
    assert(kernel_vfs_sync_file_range(&other->file, 0, length, KERNEL_SYNC_FILE_RANGE_WAIT_AFTER,
        &other->observed_writeback_error) == -KERNEL_EIO);
    assert(!kernel_vfs_sync_file_range(&file->file, 0, length, KERNEL_SYNC_FILE_RANGE_ALL,
        &file->observed_writeback_error));
    __atomic_store_n(&fail_range_node, NULL, __ATOMIC_RELEASE);
    assert(!kernel_open_file_release(&other) && !kernel_open_file_release(&file));
    assert(!kernel_vfs_unlink(mount, "/range-writeback"));
    puts("PASS range writeback: asynchronous error, distinct file cursors and successful retry");
}

static void mapped_range_batch_case(struct kernel_heap *heap, struct kernel_vfs_mount *mount)
{
    int error;
    size_t written;
    struct kernel_open_file_description *file = NULL;
    assert(!kernel_open_file_create_mode(heap, mount, "/mapped-range", 0600, &file, &error) && !error);
    file->open_flags = 2;
    assert(!kernel_vfs_file_acquire_write(&file->file));
    size_t length = 7 * BOAROS_PAGE_SIZE;
    unsigned char *bytes = malloc(length);
    assert(bytes);
    memset(bytes, 0x31, length);
    assert(!kernel_vfs_pwrite(&file->file, 0, bytes, length, &written) && written == length);
    assert(!kernel_vfs_sync_borrowing(&file->file, 0, &file->observed_writeback_error, NULL));

    /* A data-only sync of a sole dirty page should reuse the durable mapping. */
    memset(bytes, 0x44, BOAROS_PAGE_SIZE);
    assert(!kernel_vfs_pwrite(&file->file, 0, bytes, BOAROS_PAGE_SIZE, &written) &&
        written == BOAROS_PAGE_SIZE);
    __atomic_store_n(&mapped_range_continue, 1, __ATOMIC_RELEASE);
    __atomic_store_n(&mapped_range_inode, kernel_open_file_node(file)->inode, __ATOMIC_RELEASE);
    assert(!kernel_vfs_sync_borrowing(&file->file, 1, &file->observed_writeback_error, NULL));
    assert(__atomic_load_n(&mapped_range_entered, __ATOMIC_ACQUIRE));
    __atomic_store_n(&mapped_range_inode, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&mapped_range_entered, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&mapped_range_continue, 0, __ATOMIC_RELAXED);

    memset(bytes, 0x62, length);
    assert(!kernel_vfs_pwrite(&file->file, 0, bytes, length, &written) && written == length);

    __atomic_store_n(&mapped_range_inode, kernel_open_file_node(file)->inode, __ATOMIC_RELEASE);
    assert(!kernel_vfs_sync_file_range(&file->file, 0, BOAROS_PAGE_SIZE,
        KERNEL_SYNC_FILE_RANGE_WAIT_BEFORE | KERNEL_SYNC_FILE_RANGE_WRITE,
        &file->observed_writeback_error));
    while (!__atomic_load_n(&mapped_range_entered, __ATOMIC_ACQUIRE)) sched_yield();
    for (unsigned page = 2; page < 7; page += 2)
        assert(!kernel_vfs_sync_file_range(&file->file, page*BOAROS_PAGE_SIZE,
            (page+1)*BOAROS_PAGE_SIZE, KERNEL_SYNC_FILE_RANGE_WRITE, &file->observed_writeback_error));
    __atomic_store_n(&mapped_range_continue, 1, __ATOMIC_RELEASE);
    assert(!kernel_vfs_sync_file_range(&file->file, 0, length, KERNEL_SYNC_FILE_RANGE_WAIT_AFTER,
        &file->observed_writeback_error));
    assert(__atomic_load_n(&mapped_range_batches, __ATOMIC_ACQUIRE) == 1);
    __atomic_store_n(&mapped_range_inode, 0, __ATOMIC_RELEASE);
    assert(!kernel_vfs_sync_file_range(&file->file, BOAROS_PAGE_SIZE, 2*BOAROS_PAGE_SIZE,
        KERNEL_SYNC_FILE_RANGE_WRITE, &file->observed_writeback_error));
    assert(!kernel_vfs_sync_file_range(&file->file, BOAROS_PAGE_SIZE, 2*BOAROS_PAGE_SIZE,
        KERNEL_SYNC_FILE_RANGE_WAIT_AFTER, &file->observed_writeback_error));
    assert(!kernel_open_file_release(&file));
    assert(!kernel_vfs_unlink(mount, "/mapped-range"));
    free(bytes);
    puts("PASS mapped range writeback: one batch for three queued ranges, skipping dirty gaps");
}

int main(int argc,char **argv)
{
    assert(argc==2); setvbuf(stdout,0,_IONBF,0); mm_test_attach(0); mm_test_activate_task();
    kernel_futex_init();
    struct physical_page_allocator pages={0},backend_pages={0};
    struct kernel_heap heap={0},backend_heap={0};
    initialize(&pages,&heap,arena,sizeof(arena)); initialize(&backend_pages,&backend_heap,backend,sizeof(backend));
    uint64_t baseline=physical_page_available(&pages),backend_baseline=physical_page_available(&backend_pages);
    int block_only=getenv("FILE_IO_BLOCK_ONLY")!=NULL;
    int advice_only=getenv("FILE_IO_ADVICE_ONLY")!=NULL;
    int transfers_only=getenv("FILE_IO_TRANSFERS_ONLY")!=NULL;
    int direct_only=getenv("FILE_IO_DIRECT_ONLY")!=NULL;
    int range_only=getenv("FILE_IO_RANGE_ONLY")!=NULL;
    int truncate_only=getenv("FILE_IO_TRUNCATE_ONLY")!=NULL;
    int paths_only=getenv("FILE_IO_PATHS_ONLY")!=NULL;
    int directories_only=getenv("FILE_IO_DIRECTORIES_ONLY")!=NULL;
    int focused=direct_only || range_only || block_only || directories_only || advice_only ||
        transfers_only || paths_only || truncate_only || getenv("FILE_IO_VECTORS_ONLY")!=NULL;
    if (!focused) {
    borrowed_page_case(&pages);
    namespace_retiring_mount_case(&heap);
    struct ext4_bcache done_cache;
    assert(!ext4_bcache_init_dynamic(&done_cache,1,4096));
    struct ext4_buf done_buffer={.bc=&done_cache,.loading=false};
    completed_buffer_wait=1;
    boaros_lwext4_wait(&done_buffer);
    completed_buffer_wait=0;
    assert(!ext4_bcache_fini_dynamic(&done_cache));
    puts("PASS ext4 completion before wait callback: no registration and no sleep");
    }
    struct arch_mmu_page_table kernel={0}; struct arch_mmu_user_space user={0};
    assert(!riscv_sv39_page_table_init(&kernel,&pages)); kernel.state=ARCH_MMU_STATE_ACTIVE;
    assert(!arch_mmu_user_space_init(&user,&pages,&kernel) && !kernel_mm_create(&mm,&user) &&
        !kernel_mm_vma_enable(&mm,&heap) && !kernel_mm_brk_initialize(&mm,0x10000,0x20000));
    assert(!kernel_mm_check_task_domain(&mm) && !kernel_mm_context(&mm,&context));
    mm_test_context=context; /* 当前地址空间API的宿主硬件上下文，不是任务绑定。 */
    uint64_t address;
    assert(!kernel_mm_mmap_anonymous(&mm,0x100000,2*BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
    assert(!kernel_mm_mmap_anonymous(&mm,0x200000,4*BOAROS_PAGE_SIZE,KERNEL_MM_READ|KERNEL_MM_WRITE,
        KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
    if (paths_only || directories_only || block_only) {
        struct kernel_vfs_mount *memory=NULL;
        assert(!kernel_tmpfs_create(&heap,0,"",&memory));
        if (block_only) raw_block_case(&heap,memory);
        else if (directories_only) { directory_eof(&heap,memory); directory_batch_cases(&heap,memory,0); }
        else pathname_storage_case(&heap,memory);
        assert(!kernel_vfs_unmount(memory));
    }
    if (!focused) {
    futex_pin_case();
    futex_robust_cases();
#ifdef TCP_IO_CASES
    /* UNIX peer credentials hold actual task identities until both
     * endpoints close. Keep the creator attached through those checks. */
    struct kernel_task *creator=kernel_task_current();
    uint64_t pid_bitmap[KERNEL_PID_BITMAP_WORDS(64)]={0};
    struct kernel_pid identity={0};
    assert(!kernel_pid_allocator_init(&scheduler.pid_allocator,pid_bitmap,64));
    assert(!kernel_pid_registry_init(&scheduler.identities,&scheduler.pid_allocator,NULL));
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        assert(!kernel_pid_publish(&scheduler.identities,&identity));
        kernel_pid_attach(&creator->identities[KERNEL_PID_TID],&identity,KERNEL_PID_TID,creator);
        kernel_pid_attach(&creator->identities[KERNEL_PID_TGID],&identity,KERNEL_PID_TGID,creator);
    }
    unix_receive_deadline_case(&heap);
    unix_receive_error_prefix_case(&heap);
    tcp_nonblock_timeout_case(&heap,1);
    {
        KERNEL_RAW_SCOPE(guard,&kernel_wait_domain);
        kernel_pid_detach(&creator->identities[KERNEL_PID_TID]);
        kernel_pid_detach(&creator->identities[KERNEL_PID_TGID]);
        kernel_pid_put(&identity);
        assert(kernel_pid_take_retired(&scheduler.identities)==&identity);
        assert(!scheduler.pid_allocator.allocated);
    }
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
    tcp_nonblock_timeout_case(&heap,0);
    mm_test_finish();mm_test_attach(0);mm_test_activate_task();
    tcp_wait_owner_case(&heap,0);
    tcp_wait_owner_case(&heap,1);
    tcp_read_batch_case(&heap);
    tcp_usercopy_case(&heap);
#endif
    struct kernel_vfs_mount *memory=0;
    assert(!kernel_tmpfs_create(&heap,0,"",&memory)); sendfile_pipe_case(&heap,memory); file_case(&heap,memory,0);
    namespace_publication_case(&heap,memory);
    directory_eof(&heap,memory);
    vector_boundaries(&heap,memory);
    write_sequence_case(&heap,memory);
    raw_block_case(&heap,memory);
#ifdef LOOP_IO_CASES
    loop_case(&heap,memory);
#endif
    close_lock_case(&heap,memory);
    for (unsigned actors=2;actors<=4;actors+=2) for (int append=0;append<=1;append++)
        parallel_case(&heap,memory,0,actors,append);
    assert(!kernel_vfs_unmount(memory));
    }
    image=open(argv[1],O_RDWR); assert(image>=0); struct stat info; assert(!fstat(image,&info));
    if (!focused) namespace_mount_slot_case(&heap,&backend_heap,&pages,info.st_size);
    struct kernel_page_cache cache={0}; assert(!kernel_page_cache_init(&cache,&heap,&pages));
    struct kernel_block_device disk={.read=read_image,.write=write_image,.flush=flush_image,
        .capacity_bytes=info.st_size,.logical_block_size=512,.cache_mode=KERNEL_BLOCK_CACHE_WRITEBACK};
    assert(!kernel_block_register(&disk,KERNEL_BLOCK_DEVICE_NUMBER(101)));
    struct kernel_vfs_mount mount={0}; assert(!kernel_vfs_mount_ext4(&mount,&disk,&backend_heap,&cache,0));
    if (!focused || paths_only) negative_lookup_case(&heap,&mount);
    else assert(!kernel_vfs_start_journal_worker(&mount));
    if (block_only) { /* Raw device contracts ran against the private registered device. */ }
    else if (directories_only) directory_batch_cases(&heap,&mount,1);
    else if (paths_only) pathname_storage_case(&heap,&mount);
    else if (direct_only) ext4_direct_case(&heap,&mount);
    else if (range_only) {
        range_writeback_error_case(&heap,&mount,&cache);
        mapped_range_batch_case(&heap,&mount);
    }
    else if (transfers_only) transfer_cases(&heap,&mount);
    else if (truncate_only) truncate_dirty_prefix_case(&heap,&mount);
    else if (advice_only) file_advice_case(&heap,&mount,&cache);
    else if (focused) synchronous_write_ranges(&heap,&mount);
    else {
    cached_copy_case(&heap,&mount);
    namespace_retirement_case(&heap,&mount);
    namespace_snapshot_case(&heap,&mount);
    namespace_parent_snapshot_case(&heap,&mount);
    namespace_parent_case(&heap,&mount);
    namespace_open_request_case(&heap,&mount);
    namespace_create_competing_case(&heap,&mount);
    namespace_walk_qualification_case(&heap,&mount);
    namespace_walk_workspace_case(&heap,&mount);
    namespace_object_link_close_case(&heap);
    raw_mounted_flush_case(&heap,&mount,&disk);
    local_lock_close_case(&heap,&mount,&cache);
    sendfile_pipe_case(&heap,&mount);
    file_case(&heap,&mount,&cache);
    write_page_fragments(&heap,&mount);
    sparse_writeback_case(&heap,&mount);
    truncate_dirty_prefix_case(&heap,&mount);
    madvise_file_case(&heap,&mount,&cache);
    memlock_file_case(&heap,&mount,&cache);
    crossing_case(&heap,&mount,&cache);
    offset_handoff_case(&heap,&mount,&cache);
    sync_offset_case(&heap,&mount,&cache,0);
    sync_offset_case(&heap,&mount,&cache,1);
    for (unsigned actors=2;actors<=4;actors+=2) for (int append=0;append<=1;append++)
        parallel_case(&heap,&mount,&cache,actors,append);
    }
    assert(!kernel_vfs_unmount(&mount) && !kernel_page_cache_destroy(&cache));
    assert(!kernel_block_unregister(&disk)); assert(!close(image));
    if (directories_only) mm_test_finish();
    mm_test_context=0; /* 页表最终释放在可信kernel上下文。 */
    assert(!kernel_mm_release(&mm) && !physical_page_release(&pages,kernel.root_address));
    struct kernel_heap_statistics statistics;
    kernel_heap_get_statistics(&heap,&statistics); assert(!statistics.live_allocations && !statistics.current_pages);
    kernel_heap_get_statistics(&backend_heap,&statistics); assert(!statistics.live_allocations && !statistics.current_pages);
    assert(!physical_page_allocator_audit(&pages) && !physical_page_allocator_audit(&backend_pages) &&
        physical_page_available(&pages)==baseline && physical_page_available(&backend_pages)==backend_baseline);
    printf("PASS file I/O owners returned: OFD=%zu FD=%zu\n",sizeof(*control),sizeof(struct kernel_files_record));
    return 0;
}
