#include <kernel/files.h>
#include <kernel/heap.h>
#include <kernel/physical_page.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/open_file.h>
#include <kernel/mm_backend.h>
#include <kernel/signal.h>
#include <kernel/tmpfs.h>
#include <kernel/fs_context.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/syscall_fast.h>
#include <kernel/uaccess.h>
#include "../../fs/files/private.h"
#include "../../fs/open_file_internal.h"
#include "../../fs/pipe_internal.h"
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <kernel/time.h>

enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns,uint64_t *deadline)
{ *deadline=ns; return KERNEL_TIME_STATUS_OK; }
int kernel_task_identity_get_user(int32_t number,struct kernel_pid **owner)
{ (void)number;*owner=NULL;return -3; }
kernel_pid_t kernel_task_identity_user_number(const struct kernel_pid *id)
{ (void)id;__builtin_trap(); }
void kernel_task_identity_retain(struct kernel_pid *id)
{ (void)id;assert(!"anonymous files fixture has no process identity"); }
void kernel_task_identity_put(struct kernel_pid *id)
{ (void)id;assert(!"anonymous files fixture has no process identity"); }
enum kernel_task_status kernel_task_user_tid(const struct kernel_task *task, kernel_pid_t *tid)
{
    (void)task;
    (void)tid;
    return KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE;
}
enum kernel_task_status kernel_task_io_buffer_acquire(struct kernel_task_io_buffer *buffer,
    struct physical_page_allocator *allocator)
{
    uint64_t physical;
    enum physical_page_status status = physical_page_allocate(allocator, &physical);
    if (status == PHYSICAL_PAGE_STATUS_EMPTY) return KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE;
    assert(status == PHYSICAL_PAGE_STATUS_OK);
    void *data;
    assert(!physical_page_map_owned(allocator, physical, &data));
    *buffer = (struct kernel_task_io_buffer){.allocator=allocator,.physical_address=physical,.data=data};
    return KERNEL_TASK_STATUS_OK;
}
void kernel_task_io_buffer_release(struct kernel_task_io_buffer *buffer)
{
    assert(!physical_page_release(buffer->allocator,buffer->physical_address));
    *buffer = (struct kernel_task_io_buffer){0};
}
void kernel_signal_sigio(struct kernel_pid *id,int type,uint32_t uid,uint32_t euid,unsigned sig,int fd,unsigned reason)
{ (void)id;(void)type;(void)uid;(void)euid;(void)sig;(void)fd;(void)reason;assert(!"no asynchronous owner installed"); }
struct kernel_socket;
struct kernel_wait_queue *kernel_socket_async_source(struct kernel_socket *socket)
{ (void)socket;assert(!"files fixture does not install sockets");return NULL; }

void mm_test_attach(unsigned);
void mm_test_bind(struct kernel_mm *);
void mm_test_bind_files(struct kernel_files *);
extern _Thread_local uint64_t mm_test_context;
static unsigned char pool[16 * 1024 * 1024] __attribute__((aligned(16384)));
static void *access_page(uint64_t p) { return (void *)(uintptr_t)p; }
static int page_address(const void *p, uint64_t *out)
{ *out = (uintptr_t)p; return 1; }
static unsigned watch_pin, pin_entered, close_started, release_pin;
static struct kernel_files files;
static struct kernel_open_file_description *held;
static struct kernel_mm domain_mm;
static struct kernel_open_file_description *path_description;
static struct kernel_vfs_path *watched_path;
static unsigned path_acquired;
static struct kernel_fs_context shared_umask;
static pthread_barrier_t umask_round;
static uint32_t previous_umask[2];
static void *exchange_umask(void *argument)
{
    unsigned id=(unsigned)(uintptr_t)argument;
    mm_test_attach(id+1);kernel_cpu_current()->logical_id=id;
    for (unsigned i=0;i<2000;i++) {
        int barrier=pthread_barrier_wait(&umask_round);
        assert(!barrier || barrier==PTHREAD_BARRIER_SERIAL_THREAD);
        assert(!kernel_fs_context_exchange_umask(&shared_umask,id?0200:0100,&previous_umask[id]));
        barrier=pthread_barrier_wait(&umask_round);
        assert(!barrier || barrier==PTHREAD_BARRIER_SERIAL_THREAD);
    }
    return NULL;
}
static void umask_case(struct kernel_heap *heap)
{
    struct kernel_vfs_mount *mount=NULL;
    assert(!kernel_tmpfs_create(heap,0,"",&mount) && !kernel_fs_context_create(&shared_umask,mount,heap));
    assert(!pthread_barrier_init(&umask_round,NULL,3));
    pthread_t threads[2];
    for (unsigned id=0;id<2;id++) assert(!pthread_create(&threads[id],NULL,exchange_umask,(void *)(uintptr_t)id));
    for (unsigned i=0;i<2000;i++) {
        uint32_t unused;
        assert(!kernel_fs_context_exchange_umask(&shared_umask,0022,&unused));
        int barrier=pthread_barrier_wait(&umask_round);
        assert(!barrier || barrier==PTHREAD_BARRIER_SERIAL_THREAD);
        barrier=pthread_barrier_wait(&umask_round);
        assert(!barrier || barrier==PTHREAD_BARRIER_SERIAL_THREAD);
        uint32_t final=kernel_fs_context_umask(&shared_umask);
        assert((previous_umask[0]==0022 && previous_umask[1]==0100 && final==0200) ||
            (previous_umask[1]==0022 && previous_umask[0]==0200 && final==0100));
    }
    for (unsigned id=0;id<2;id++) assert(!pthread_join(threads[id],NULL));
    assert(!pthread_barrier_destroy(&umask_round) && !kernel_fs_context_release(&shared_umask) && !kernel_vfs_unmount(mount));
    mm_test_attach(0);
    puts("PASS shared fs-context umask: 2000 simultaneous exchanges return one valid order and final value");
}
int __real_kernel_vfs_path_acquire(struct kernel_vfs_path *);
int __wrap_kernel_vfs_path_acquire(struct kernel_vfs_path *path)
{
    if (path==watched_path) {
        assert(path_description && "OFD pin ended before the borrowed path acquired its own owner");
        path_acquired=1;
    }
    return __real_kernel_vfs_path_acquire(path);
}
enum kernel_open_file_status __real_kernel_open_file_release(struct kernel_open_file_description **);
enum kernel_open_file_status __wrap_kernel_open_file_release(struct kernel_open_file_description **owner)
{
    if (path_description && *owner==path_description) {
        /* 精确交错：guard归还前关闭槽owner，让pin成为最后OFD引用。 */
        path_description=0;
        int64_t result;
        assert(!kernel_files_close(&files,5,&result) && !result);
    }
    return __real_kernel_open_file_release(owner);
}
static void directory_pin_handoff(struct kernel_heap *heap,int metadata)
{
    files=(struct kernel_files){0};
    struct kernel_vfs_mount *mount=0;
    struct kernel_vfs_path *root=0,*path=0;
    struct kernel_open_file_description *description=0;
    struct kernel_fs_context fs={0};
    int result;
    assert(!kernel_tmpfs_create(heap,0,"",&mount));
    assert(!kernel_vfs_path_root(mount,heap,&root));
    if (metadata) assert(!kernel_fs_context_create(&fs,mount,heap));
    assert(!kernel_vfs_mkdir_at(root,root,"/dir",0755,0));
    assert(!kernel_open_file_create_at(heap,root,root,"/dir",&(const struct kernel_vfs_open_request){.flags=KERNEL_VFS_OPEN_FOLLOW},&description, NULL,&result) && !result);
    assert(!kernel_files_create(&files,heap));
    watched_path=description->file.path; path_description=description; path_acquired=0;
    assert(watched_path!=root); /* root/cwd不能替被观察目录额外持path引用。 */
    assert(!kernel_files_install_new_owned_at(&files,5,0,&description));
    if (metadata) {
        uint64_t address;
        size_t copied;
        int64_t linux_result;
        mm_test_bind(&domain_mm);
        assert(!kernel_mm_context(&domain_mm,&mm_test_context));
        assert(!kernel_mm_mmap_anonymous(&domain_mm,0x300000,BOAROS_PAGE_SIZE,
            KERNEL_MM_READ|KERNEL_MM_WRITE,KERNEL_MM_MAP_FIXED_NOREPLACE,&address));
        assert(!kernel_copy_to_user(&domain_mm,address,"",1,&copied) && copied==1);
        assert(!kernel_files_utimensat(&files,&fs,&domain_mm,5,address,0,
            KERNEL_FILES_AT_EMPTY_PATH,&linux_result) && !linux_result);
        assert(!kernel_mm_munmap(&domain_mm,address,BOAROS_PAGE_SIZE));
        mm_test_bind(0);
        mm_test_context=0;
    } else assert(!kernel_files_path_start(&files,0,5,"child",&path) && path==watched_path);
    assert(path_acquired && !path_description);
    watched_path=0;
    if (path) assert(!kernel_vfs_path_release(&path));
    if (metadata) assert(!kernel_fs_context_release(&fs));
    assert(!kernel_files_release(&files));
    assert(!kernel_vfs_path_release(&root) && !kernel_vfs_unmount(mount));
    files=(struct kernel_files){0};
}
#ifdef PIPE_CONCURRENCY_CASES
static unsigned signal_calls;
enum kernel_signal_status kernel_signal_send_task(struct kernel_task *task,uint32_t sig,kernel_pid_t sender)
{ (void)task; (void)sig; (void)sender; signal_calls++; return KERNEL_SIGNAL_STATUS_INVALID_STATE; }
void kernel_signal_note_syscall_restart(struct kernel_task *task)
{ (void)task; assert(!"pipe core invoked user signal context"); }
static void broken_kernel_writer(struct kernel_heap *heap)
{
    struct kernel_pipe *pipe=0; struct kernel_open_file_description *a=0,*b=0;
    assert(!kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_READ,0,&a));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_WRITE,0,&b));
    assert(!kernel_open_file_release(&a));
    struct kernel_pipe_result result;
    assert(!kernel_pipe_write_buffer(pipe,"x",1,1,&result) && result.bytes==-32 && result.broken && !signal_calls);
    assert(!kernel_open_file_release(&b));
}
#endif
static struct kernel_files views[4];
static void forbidden_pipe_callback(struct kernel_wait_node *node,uint32_t reason,uint64_t event)
{ (void)event; (void)node; (void)reason; assert(!"publication notified a domain-external observer"); }
static void reject_external_pipe_owner(struct kernel_heap *heap)
{
    files=(struct kernel_files){0};
    struct kernel_files ordinary={0};
    struct kernel_pipe *pipe=0;
    struct kernel_open_file_description *a=0,*b=0,*external=0;
    assert(!kernel_files_create(&files,heap));
    assert(!kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,1,0,&a));
    assert(!kernel_open_file_create_pipe(heap,pipe,2,0,&b));
    assert(!kernel_files_install_new_owned_at(&files,0,0,&a));
    assert(!kernel_files_install_new_owned_at(&files,1,0,&b));
    assert(!kernel_files_fork(&ordinary,&files));
    assert(!kernel_files_check_task_domain(&files,&domain_mm));
    assert(!kernel_files_release(&ordinary));
    struct kernel_open_file_pipe_pin pin={0};
    assert(!kernel_open_file_pipe_pin(files.record->slots[0].description,0,&pin));
    assert(!kernel_open_file_pipe_finish(heap,&pin,0,&external));
    assert(!kernel_files_check_task_domain(&files,&domain_mm));
    assert(!kernel_open_file_release(&external));
    struct kernel_wait_node observer={0};
    kernel_wait_node_init_callback(&observer,forbidden_pipe_callback,0);
    kernel_wait_queue_add(&pipe->read_queue,&observer);
    assert(kernel_files_check_task_domain(&files,&domain_mm)==KERNEL_FILES_STATUS_STATE);
    assert(!kernel_wait_node_remove_sync(&observer));
    /* 本表内dup有多个槽owner，却只对应一个端点，仍可启用。 */
    int64_t result;
    assert(!kernel_files_dup(&files,0,&result) && result==2);
    assert(!kernel_files_check_task_domain(&files,&domain_mm));
    assert(!kernel_files_release(&files));
    puts("PASS common pipe owners: ordinary aliases and independent OFDs admitted; unsupported observers rejected");
}
/* 域接纳不能仍只识别pipe；控制引用保持后端末次释放在CPU0。 */
static void regular_file_domain(struct kernel_heap *heap)
{
    struct kernel_vfs_mount *mount=0;
    struct kernel_open_file_description *control=0,*slot=0;
    int error; int64_t result;
    assert(!kernel_tmpfs_create(heap,0,"",&mount));
    assert(!kernel_open_file_create_mode(heap,mount,"/regular",0600,&control,&error) && !error);
    control->open_flags=2;
    files=(struct kernel_files){0};
    assert(!kernel_files_create(&files,heap));
    slot=control; assert(!kernel_open_file_acquire(slot));
    assert(!kernel_files_install_new_owned_at(&files,0,0,&slot));
    assert(!kernel_open_file_release(&control));
    assert(!kernel_files_check_task_domain(&files,&domain_mm));
    assert(!kernel_files_pin(&files,0,&control,&result) && !result);
    assert(!kernel_files_check_task_domain(&files,&domain_mm) &&
        "same-arena regular OFD with a CPU0 control owner was rejected");
    struct kernel_files ordinary={0};
    assert(!kernel_files_create(&ordinary,heap));
    slot=control; assert(!kernel_open_file_acquire(slot));
    assert(!kernel_files_install_shared_acquired_at(&ordinary,0,0,&slot) && !slot);
    assert(!kernel_files_release(&ordinary));
    mm_test_attach(1); mm_test_bind(&domain_mm); mm_test_bind_files(&files);
    assert(!kernel_files_dup(&files,0,&result) && result==1);
    assert(!kernel_files_close(&files,0,&result) && !result);
    assert(!kernel_files_close(&files,1,&result) && !result);
    assert(__atomic_load_n(&control->references,__ATOMIC_ACQUIRE)==1);
    mm_test_attach(0);
    assert(!kernel_files_release(&files));
    assert(!kernel_open_file_release(&control) && !kernel_vfs_unmount(mount));
    puts("PASS regular FD domain, cross-CPU dup/close, CPU0 final backend owner");
}
static unsigned allocated[4][192], group_ready, group_release;
static _Thread_local unsigned fail_growth,fail_next_allocation,fail_bitmap;
static unsigned maximum_copy, metadata_acquisitions;
#ifdef PIPE_CONCURRENCY_CASES
static _Thread_local struct kernel_raw_lock *measured_pipe_metadata;
static _Thread_local unsigned pipe_metadata_acquisitions;
#endif
void *__real_memcpy(void *,const void *,size_t);
void *__wrap_memcpy(void *dst,const void *src,size_t length)
{
    struct kernel_raw_guard *guard=kernel_cpu_current()->raw_locks;
    if (guard && guard->lock->rank==KERNEL_RAW_RANK_OBJECT) {
        assert(length<=8192 && "FD expansion copied more than 8KiB under raw lock");
        unsigned old=__atomic_load_n(&maximum_copy,__ATOMIC_RELAXED);
        while (old<length && !__atomic_compare_exchange_n(&maximum_copy,&old,
            (unsigned)length,1,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) {}
    }
    return __real_memcpy(dst,src,length);
}
void __real_kernel_raw_lock_acquire(struct kernel_raw_lock *,struct kernel_raw_guard *);
void __wrap_kernel_raw_lock_acquire(struct kernel_raw_lock *lock,struct kernel_raw_guard *guard)
{
    if (lock->rank==KERNEL_RAW_RANK_OBJECT)
        __atomic_fetch_add(&metadata_acquisitions,1,__ATOMIC_RELAXED);
#ifdef PIPE_CONCURRENCY_CASES
    if (lock==measured_pipe_metadata) pipe_metadata_acquisitions++;
#endif
    __real_kernel_raw_lock_acquire(lock,guard);
}
void __real_kernel_raw_rwlock_write_acquire(struct kernel_raw_rwlock *,struct kernel_raw_guard *);
void __wrap_kernel_raw_rwlock_write_acquire(struct kernel_raw_rwlock *lock,struct kernel_raw_guard *guard)
{
    if (lock->writer.rank==KERNEL_RAW_RANK_OBJECT)
        __atomic_fetch_add(&metadata_acquisitions,1,__ATOMIC_RELAXED);
    __real_kernel_raw_rwlock_write_acquire(lock,guard);
}
void __real_kernel_raw_rwlock_read_acquire(struct kernel_raw_rwlock *,struct kernel_raw_read_guard *);
void __wrap_kernel_raw_rwlock_read_acquire(struct kernel_raw_rwlock *lock,struct kernel_raw_read_guard *guard)
{
    if (lock->writer.rank==KERNEL_RAW_RANK_OBJECT)
        __atomic_fetch_add(&metadata_acquisitions,1,__ATOMIC_RELAXED);
    __real_kernel_raw_rwlock_read_acquire(lock,guard);
}
enum kernel_heap_status __real_kernel_heap_allocate_zeroed(struct kernel_heap *,size_t,size_t,void **);
enum kernel_heap_status __wrap_kernel_heap_allocate_zeroed(struct kernel_heap *heap,size_t count,size_t size,void **owner)
{
    assert(!kernel_cpu_current()->raw_locks && "FD candidate allocation under raw protection");
    if(fail_next_allocation) { fail_next_allocation=0;return KERNEL_HEAP_STATUS_EMPTY; }
    if (fail_growth && size==sizeof(struct kernel_file_slot) && count>32) {
        fail_growth=0; return KERNEL_HEAP_STATUS_EMPTY;
    }
    if (fail_bitmap && size==sizeof(struct kernel_fd_bits) &&
        count==KERNEL_FILES_BITMAP_WORDS(KERNEL_FILES_MAX_CAPACITY)) {
        fail_bitmap=0; return KERNEL_HEAP_STATUS_EMPTY;
    }
    return __real_kernel_heap_allocate_zeroed(heap,count,size,owner);
}
static void *dup_group(void *p)
{
    unsigned id=(unsigned)(uintptr_t)p;
    mm_test_attach(id); mm_test_bind(&domain_mm); mm_test_bind_files(&views[id]);
    int64_t result;
    for (unsigned i=0;i<192;i++) {
        assert(!kernel_files_dup(&views[id],1,&result) && result>=0 && result<1024);
        allocated[id][i]=(unsigned)result;
    }
    __atomic_fetch_add(&group_ready,1,__ATOMIC_RELEASE);
    while (!__atomic_load_n(&group_release,__ATOMIC_ACQUIRE)) sched_yield();
    for (unsigned i=0;i<192;i++)
        assert(!kernel_files_close(&views[id],allocated[id][i],&result) && !result);
    assert(!kernel_files_release(&views[id]));
    mm_test_bind_files(0); mm_test_bind(0);
    return 0;
}
static int tracing;
int kernel_bpf_trace_active(void) { return tracing; }

static void scalar_file_entry(void)
{
    struct kernel_task task={0};
    for (uint32_t cmd=0;cmd<=KERNEL_FILES_F_CREATED_QUERY;cmd++) {
        bool query=cmd==KERNEL_FILES_F_GETFD || cmd==KERNEL_FILES_F_GETFL ||
            cmd==KERNEL_FILES_F_CREATED_QUERY;
        assert(kernel_syscall_query_flags(cmd)==query);
    }
    for (uint64_t n=0;n<512;n++) {
        bool eligible=n==25 || n==56 || n==57 || n==63 || n==64 ||
            n==67 || n==68 || n==79 || n==80;
        assert(kernel_syscall_can_direct_file(&task,false,n)==eligible);
        assert(!kernel_syscall_can_direct_file(&task,true,n));
        task.seccomp_mode=2;
        assert(!kernel_syscall_can_direct_file(&task,false,n));
        task.seccomp_mode=0;
        tracing=1;
        assert(!kernel_syscall_can_direct_file(&task,false,n));
        tracing=0;
    }
    assert(!kernel_syscall_can_direct_file(&task,false,(UINT64_C(1)<<32)|56));
}

static void lowest_available_fd_case(struct kernel_heap *heap)
{
    struct kernel_files table={0}, copy={0}, without_range={0}, shared={0};
    struct kernel_open_file_description *source=0;
    struct kernel_pipe *pipe=0;
    int64_t result;
    uint32_t fd, second;
    int error;

    assert(!kernel_files_create(&table,heap));
    assert(!kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_READ,0,&source));
    assert(!kernel_files_install_new_owned_at(&table,0,0,&source));
    for (uint32_t i=1;i<=69;i++)
        assert(!kernel_files_dup(&table,0,&result) && result==i);
    fail_bitmap=1;
    assert(!kernel_files_dup3(&table,0,513,0,&result) && result==-KERNEL_ENOMEM && !fail_bitmap);
    struct kernel_files_statistics stats;
    kernel_files_get_statistics(&table,&stats);
    assert(stats.capacity==128 && stats.current_open_fds==70);
    assert(!kernel_files_dup3(&table,0,513,0,&result) && result==513);
    assert(!kernel_files_close_range(&table,63,64,0,0));
    assert(!kernel_files_find_free_fd(&table,&fd,&error) && !error && fd==63);
    struct kernel_files_fd_reservation pending={&table,fd};
    assert(!kernel_files_close_range(&table,fd,fd,1,0));
    assert(!kernel_files_close_range(&table,fd,fd,0,0));
    assert(!kernel_files_dup3(&table,0,fd,0,&result) && result==-KERNEL_EBUSY);

    assert(!kernel_files_acquire(&shared,&table));
    shared.nofile_limit=65;
    assert(!kernel_files_find_two_free_fds(&shared,&fd,&second,&result) &&
        result==-KERNEL_EMFILE && fd==64);
    assert(!kernel_files_fcntl(&shared,0,KERNEL_FILES_F_DUPFD_CLOEXEC,63,&result) && result==64);
    assert(!kernel_files_dup(&shared,0,&result) && result==-KERNEL_EMFILE);
    assert(!kernel_files_fcntl(&shared,0,KERNEL_FILES_F_DUPFD,65,&result) && result==-KERNEL_EINVAL);
    assert(!kernel_files_release(&shared));

    fail_bitmap=1;
    assert(kernel_files_fork(&copy,&table)==KERNEL_FILES_STATUS_NO_MEMORY && !fail_bitmap);
    assert(!kernel_files_fork(&copy,&table));
    assert(!kernel_files_dup(&copy,0,&result) && result==63);
    assert(!kernel_files_fcntl(&copy,0,KERNEL_FILES_F_DUPFD,513,&result) && result==514);
    assert(!kernel_files_release(&copy));
    assert(!kernel_files_fork_except(&without_range,&table,61,68));
    assert(!kernel_files_dup(&without_range,0,&result) && result==61);
    assert(!kernel_files_fcntl(&without_range,0,KERNEL_FILES_F_DUPFD,68,&result) && result==68);
    assert(!kernel_files_release(&without_range));

    assert(!kernel_files_pin(&table,0,&source,&result) && !result);
    assert(!kernel_files_install_shared_acquired_at(&table,pending.fd,0,&source));
    pending.files=0;
    assert(!kernel_files_fcntl(&table,63,KERNEL_FILES_F_GETFD,0,&result) && result==1);
    assert(!kernel_files_close_on_exec(&table));
    assert(!kernel_files_dup(&table,0,&result) && result==63);
    assert(!kernel_files_dup(&table,0,&result) && result==64);
    assert(!kernel_files_release(&table));
    puts("PASS lowest FD across bitmap words, shared limits, reservations and fork");
}
static void small_fork_case(struct kernel_heap *heap)
{
    mm_test_bind(&domain_mm);
    struct kernel_task *task=kernel_task_current();
    task->arch.user_mode=1;
    struct kernel_files *parent=&task->files, child={0}, shared={0}, copy={0};
    struct kernel_open_file_description *a=0, *b=0;
    struct kernel_pipe *pipe=0;
    int64_t result;
    int error;
    uint32_t fd;
    assert(!kernel_files_create(parent,heap) && !kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_READ,0,&a));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_WRITE,0,&b));
    assert(!kernel_files_install_new_owned_at(parent,0,0,&a));
    assert(!kernel_files_find_free_fd(parent,&fd,&error) && !error && fd==1);
    struct kernel_files_fd_reservation pending={parent,fd};
    assert(!kernel_files_install_new_owned_at(parent,15,KERNEL_FILES_FD_CLOEXEC,&b));
    a=parent->record->slots[0].description;
    b=parent->record->slots[15].description;

    /* Refusal at the last slot must also drop the already copied prefix. */
    assert(a->references==1 && b->references==1);
    b->references=UINT32_MAX;
    assert(kernel_files_fork(&child,parent)==KERNEL_FILES_STATUS_STATE);
    assert(a->references==1 && b->references==UINT32_MAX);
    b->references=1;
    child=(struct kernel_files){0};
    struct kernel_heap_statistics before,after;
    kernel_heap_get_statistics(heap,&before);
    unsigned locks=metadata_acquisitions;
    assert(!kernel_files_fork(&child,parent) && metadata_acquisitions==locks);
    kernel_heap_get_statistics(heap,&after);
    assert(after.live_allocations==before.live_allocations+1);
    assert(a->references==2 && b->references==2 && child.record->next_fd==1 &&
        child.record->statistics.close_on_exec_fds==1);
    assert(!kernel_files_dup(&child,0,&result) && result==1);
    assert(!kernel_files_dup3(parent,0,1,0,&result) && result==-KERNEL_EBUSY);
    kernel_files_cancel_reservation(&pending);
    fail_next_allocation=1;
    assert(!kernel_files_dup3(&child,0,16,0,&result) && result==-KERNEL_ENOMEM && !fail_next_allocation);
    assert(!kernel_files_dup3(&child,0,16,0,&result) && result==16);
    assert(!kernel_files_close_on_exec(&child) && b->references==1);
    assert(!kernel_files_release(&child) && a->references==1);

    assert(!kernel_files_acquire(&shared,parent));
    locks=metadata_acquisitions;
    assert(!kernel_files_fork(&copy,parent) && metadata_acquisitions>locks);
    assert(!kernel_files_release(&copy) && !kernel_files_release(&shared));
    assert(!kernel_files_release(parent));
    task->arch.user_mode=0;
    mm_test_bind(0);
    puts("PASS sole FD fork, reference rollback, reservation isolation, growth and shared fallback");
}
static void concurrent_dup_case(struct kernel_heap *heap,unsigned actors)
{
    files=(struct kernel_files){0};
    assert(!kernel_files_create(&files,heap));
    struct kernel_pipe *pipe=0; struct kernel_open_file_description *a=0,*b=0;
    assert(!kernel_pipe_create(heap,&pipe));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_READ,0,&a));
    assert(!kernel_open_file_create_pipe(heap,pipe,KERNEL_PIPE_ENDPOINT_WRITE,0,&b));
    assert(!kernel_files_install_new_owned_at(&files,0,0,&a));
    assert(!kernel_files_install_new_owned_at(&files,1,0,&b));
    assert(!kernel_files_check_task_domain(&files,&domain_mm));
    group_ready=group_release=0;
    pthread_t threads[4];
    for (unsigned i=0;i<actors;i++) {
        views[i]=(struct kernel_files){0};
        assert(!kernel_files_acquire(&views[i],&files));
        assert(!pthread_create(&threads[i],0,dup_group,(void *)(uintptr_t)i));
    }
    while (__atomic_load_n(&group_ready,__ATOMIC_ACQUIRE)!=actors) sched_yield();
    unsigned owner[1024]={0}; owner[0]=owner[1]=1;
    for (unsigned i=0;i<actors;i++) for (unsigned j=0;j<192;j++)
        assert(!owner[allocated[i][j]]++ && "FD handed to two callers");
    struct kernel_files_statistics stats;
    kernel_files_get_statistics(&files,&stats);
    assert(stats.current_open_fds==2+actors*192 && stats.capacity==(actors==2?512:1024));
    __atomic_store_n(&group_release,1,__ATOMIC_RELEASE);
    for (unsigned i=0;i<actors;i++) assert(!pthread_join(threads[i],0));
    kernel_files_get_statistics(&files,&stats);
    assert(stats.current_open_fds==2);
    /* Internal failures publish no Linux result or descriptor reservation. */
    struct kernel_files missing={0};
    uint32_t fd;
    int64_t result=INT64_MAX;
    assert(kernel_files_find_two_free_fds(&files,&fd,NULL,&result)==KERNEL_FILES_STATUS_INVALID_ARGUMENT);
    assert(result==INT64_MAX);
    assert(kernel_files_memfd(&missing,"memfd:missing",0,&result)==KERNEL_FILES_STATUS_INVALID_ARGUMENT);
    assert(result==INT64_MAX);
    /* 预留不可被dup3接管；取消后恢复最低可用编号。 */
    int error;
    assert(!kernel_files_find_free_fd(&files,&fd,&error) && !error && fd==2);
    struct kernel_files_fd_reservation reservation={&files,fd};
    assert(!kernel_files_dup3(&files,1,fd,0,&result) && result==-16);
    kernel_files_cancel_reservation(&reservation);
    assert(!kernel_files_dup(&files,1,&result) && result==2);
    assert(!kernel_files_fcntl(&files,2,KERNEL_FILES_F_SETFD,1,&result) && !result);
    assert(!kernel_files_fcntl(&files,2,KERNEL_FILES_F_SETFL,KERNEL_FILES_O_NONBLOCK,&result) && !result);
    assert(!kernel_files_fcntl(&files,1,KERNEL_FILES_F_GETFL,0,&result) &&
        result==(KERNEL_FILES_O_NONBLOCK|1));
    assert(!kernel_files_fcntl(&files,1,8,0,&result) && result==0);
    assert(!kernel_files_fcntl(&files,1,9,0,&result) && result==0);
    assert(!kernel_files_fcntl(&files,1,10,64,&result) && result==0);
    assert(!kernel_files_fcntl(&files,2,11,0,&result) && result==64);
    assert(!kernel_files_fcntl(&files,1,10,65,&result) && result==-22);
    assert(!kernel_files_fcntl(&files,2,KERNEL_FILES_F_SETFL,020000U,&result) && result==0);
    assert(!kernel_files_fcntl(&files,1,KERNEL_FILES_F_GETFL,0,&result) && result==(020000U|1));
    assert(!kernel_files_fcntl(&files,1,KERNEL_FILES_F_SETFL,0,&result) && result==0);
    assert(!kernel_files_close_on_exec(&files));
    kernel_files_get_statistics(&files,&stats);
    assert(stats.current_open_fds==2 && !stats.close_on_exec_fds);
    pid_t child=fork(); assert(child>=0);
    if (!child) {
        files.record->references=0;
        /* 引用不变量在实际引用变更处检查，不给每次查槽增加全记录审计。 */
        kernel_files_release(&files);
        _exit(0);
    }
    int status; assert(waitpid(child,&status,0)==child);
    assert(WIFSIGNALED(status) && WTERMSIG(status)==SIGILL && "live FD record lost ownership without a fatal trap");
    assert(!kernel_files_release(&files));
    printf("PASS %u threads shared FD growth, unique owners, reservations and status flags\n",actors);
}
enum kernel_open_file_status __real_kernel_open_file_acquire(struct kernel_open_file_description *);
enum kernel_open_file_status __wrap_kernel_open_file_acquire(struct kernel_open_file_description *file)
{
    if (__atomic_exchange_n(&watch_pin, 0, __ATOMIC_ACQ_REL)) {
        /* lookup和取得引用之间必须有实际互斥，关本核IRQ不能覆盖另一CPU。 */
        assert(kernel_cpu_current()->raw_locks && "FD lookup-to-OFD acquire is unprotected");
        __atomic_store_n(&pin_entered, 1, __ATOMIC_RELEASE);
        while (!__atomic_load_n(&release_pin, __ATOMIC_ACQUIRE)) sched_yield();
    }
    return __real_kernel_open_file_acquire(file);
}
static void *pin_thread(void *p)
{
    (void)p; mm_test_attach(0);
    int64_t result;
    assert(!kernel_files_pin(&files, 0, &held, &result) && !result && held);
    return 0;
}
static void *close_thread(void *p)
{
    (void)p; mm_test_attach(0);
    __atomic_store_n(&close_started, 1, __ATOMIC_RELEASE);
    int64_t result;
    assert(!kernel_files_close(&files, 0, &result) && !result);
    return 0;
}
static void *count_statistics(void *unused)
{
    (void)unused; mm_test_attach(0);
    for (unsigned i=0;i<10000;i++) KERNEL_FILES_NOTE(&files,read_calls,1);
    return 0;
}
#ifdef PIPE_CONCURRENCY_CASES
#include "pipe_cases.h"
#endif
int main(void)
{
    kernel_files_enable_io_statistics();
    setvbuf(stdout, 0, _IONBF, 0); mm_test_attach(0);
    struct physical_page_allocator pages = {0}; struct kernel_heap heap = {0};
    struct boot_memory_layout layout = {.usable_count=1,
        .usable={{(uintptr_t)pool, sizeof(pool)}}};
    assert(!physical_page_allocator_init(&pages, &layout) &&
        !physical_page_allocator_bind_access(&pages, access_page) &&
        !physical_page_allocator_finalize(&pages) &&
        !kernel_heap_init(&heap, &pages, page_address));
    uint64_t baseline=physical_page_available(&pages);
    umask_case(&heap);
    scalar_file_entry();
    lowest_available_fd_case(&heap);
    small_fork_case(&heap);
    directory_pin_handoff(&heap,0);
    assert(!kernel_files_create(&files, &heap));
    struct kernel_pipe *pipe = 0;
    struct kernel_open_file_description *read = 0, *write = 0;
    assert(!kernel_pipe_create(&heap, &pipe));
    assert(!kernel_open_file_create_pipe(&heap, pipe, KERNEL_PIPE_ENDPOINT_READ, 0, &read));
    assert(!kernel_open_file_create_pipe(&heap, pipe, KERNEL_PIPE_ENDPOINT_WRITE, 0, &write));
    assert(!kernel_files_install_new_owned_at(&files, 0, 0, &read));
    assert(!kernel_files_install_new_owned_at(&files, 1, 0, &write));
    unsigned locks_before=metadata_acquisitions;
    assert(kernel_files_is_live(&files));
    KERNEL_FILES_NOTE(&files,read_calls,7);
    assert(metadata_acquisitions==locks_before);
    pthread_t counters[4];
    for (unsigned i=0;i<4;i++) assert(!pthread_create(&counters[i],0,count_statistics,0));
    for (unsigned i=0;i<4;i++) assert(!pthread_join(counters[i],0));
    struct kernel_files_statistics counts;
    kernel_files_get_statistics(&files,&counts);
    assert(counts.read_calls==40007);
    watch_pin=1;
    pthread_t pin, close;
    assert(!pthread_create(&pin, 0, pin_thread, 0));
    while (!__atomic_load_n(&pin_entered, __ATOMIC_ACQUIRE)) sched_yield();
    /* The first lookup is still between finding the slot and taking its
     * reference. A second reader may finish, but close must wait for both. */
    struct kernel_open_file_description *second = NULL;
    int64_t read_status;
    assert(!kernel_files_pin(&files,0,&second,&read_status) && !read_status && second);
    assert(!kernel_open_file_release(&second));
    assert(!pthread_create(&close, 0, close_thread, 0));
    while (!__atomic_load_n(&close_started, __ATOMIC_ACQUIRE)) sched_yield();
    __atomic_store_n(&release_pin, 1, __ATOMIC_RELEASE);
    assert(!pthread_join(pin, 0) && !pthread_join(close, 0));
    assert(kernel_files_fd_matches(&files,0,0));
    assert(!kernel_open_file_release(&held));
    int64_t result;
    fail_growth=1;
    assert(!kernel_files_dup3(&files,1,63,0,&result) && result==-12 && !fail_growth);
    struct kernel_files_statistics before;
    kernel_files_get_statistics(&files,&before);
    assert(before.capacity==32 && before.current_open_fds==1);
    watch_pin=1;
    assert(!kernel_files_dup3(&files, 1, 1023, 0, &result) && result==1023);
    assert(!kernel_files_close(&files, 1023, &result) && !result);
    assert(!kernel_files_close(&files, 1, &result) && !result);
    assert(!kernel_files_release(&files));
    struct arch_mmu_page_table kernel={0}; struct arch_mmu_user_space space={0};
    assert(!riscv_sv39_page_table_init(&kernel,&pages)); kernel.state=ARCH_MMU_STATE_ACTIVE;
    assert(!arch_mmu_user_space_init(&space,&pages,&kernel) &&
        !kernel_mm_create(&domain_mm,&space) && !kernel_mm_vma_enable(&domain_mm,&heap));
    assert(!kernel_mm_brk_initialize(&domain_mm,0x10000,0x20000));
    assert(!kernel_mm_check_task_domain(&domain_mm));
    directory_pin_handoff(&heap,1);
    reject_external_pipe_owner(&heap);
    regular_file_domain(&heap);
    concurrent_dup_case(&heap,2); concurrent_dup_case(&heap,4);
#ifdef PIPE_CONCURRENCY_CASES
    broken_kernel_writer(&heap);
    pipe_cases(&heap);
#endif
    assert(!kernel_mm_release(&domain_mm));
#ifdef PIPE_CONCURRENCY_CASES
    assert(!kernel_open_file_release(&buffer_owner) && !kernel_vfs_unmount(buffer_mount));
#endif
    assert(!physical_page_release(&pages,kernel.root_address));
    assert(!physical_page_allocator_audit(&pages));
    struct kernel_heap_statistics final;
    kernel_heap_get_statistics(&heap,&final);
    assert(!final.live_allocations);
    assert(!final.current_pages && physical_page_available(&pages)==baseline);
    assert(sizeof(struct kernel_files_record)<=256);
    assert(maximum_copy && maximum_copy<=8192 && metadata_acquisitions);
    printf("FD record=%zu pipe=%zu max raw copy=%u acquisitions=%u\n",
        sizeof(struct kernel_files_record),sizeof(struct kernel_pipe),maximum_copy,metadata_acquisitions);
    puts("PASS FD lookup pins owner before concurrent close");
}
