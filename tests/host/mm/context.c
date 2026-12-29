#include "../../../kernel/sched/private.h"
#include "../../../fs/open_file_internal.h"
#include <kernel/time.h>
#include <kernel/ipc_namespace.h>
#include <assert.h>
#include <sched.h>
#include <pthread.h>
__attribute__((weak)) void kernel_memory_compact(struct physical_page_allocator *allocator)
{ (void)allocator; assert(!"Task enumeration is outside this fixture"); }
/* These fixtures supply tmpfs/disk objects. A real procfs implementation, when
 * linked, overrides classification; selecting IPC without it is a fixture bug. */
__attribute__((weak)) struct kernel_pid_registry *kernel_proc_view_acquire(void)
{ assert(!"PID view is outside this fixture");return NULL; }
__attribute__((weak)) void kernel_proc_view_release(struct kernel_pid_registry *view)
{ (void)view;assert(!"PID view is outside this fixture"); }
__attribute__((weak)) int kernel_procfs_ipc_file(const struct kernel_vfs_file *file)
{ (void)file;return 0; }
__attribute__((weak)) int kernel_procfs_shm_limits_open(const struct kernel_vfs_file *file,
    struct kernel_shm_limits **owner)
{ (void)file; (void)owner; return 0; }
__attribute__((weak)) int kernel_procfs_user_map_open(const struct kernel_vfs_file *file,
    struct kernel_namespace **owner)
{ (void)file; (void)owner; return 0; }
__attribute__((weak)) void kernel_ipc_shm_limits_put(struct kernel_shm_limits *limits)
{ assert(!limits); }
__attribute__((weak)) int kernel_ipc_shm_limit_read(const struct kernel_shm_limits *limits,
    enum kernel_shm_limit which, uint64_t *value)
{ (void)limits; (void)which; (void)value; assert(!"SHM limits are outside this fixture"); return 0; }
__attribute__((weak)) int kernel_procfs_kpageflags_file(const struct kernel_vfs_file *file)
{ (void)file;return 0; }
__attribute__((weak)) int kernel_procfs_pagemap_open(const struct kernel_vfs_file *file,
    struct kernel_heap *heap, struct kernel_mm_pagemap **view)
{ (void)file; (void)heap; (void)view; return 0; }
__attribute__((weak)) struct kernel_namespace *kernel_task_ipc_namespace(void)
{ assert(!"IPC namespace is outside this fixture");return NULL; }
#if !defined(FILE_IO_CASES) && !defined(FILES_PIPE_CASES) && !defined(CACHE_MM_CASES)
/* Mapping/source-only fixtures do not create asynchronous OFD subscriptions. */
void kernel_open_file_async_close(struct kernel_open_file_description *file)
{ assert(file && !file->async_io); }
#endif

/* 宿主无法汇编目标架构指令；ELF 布局测试可用自己的强符号覆盖。 */
__asm__(".pushsection .rodata\n"
        ".weak arch_elf_vdso_start,arch_elf_vdso_end\n"
        "arch_elf_vdso_start:\n.byte 0x73,0,0,0\n"
        "arch_elf_vdso_end:\n.popsection\n");

_Thread_local uintptr_t sync_test_irq = 1;
_Thread_local uint64_t mm_test_context;
_Thread_local int mm_test_wrong_owner;
static _Thread_local struct kernel_cpu cpu;
static _Thread_local struct kernel_io_context io, other_io;
/* Hosted actors run on pthread stacks, outside the guest's stack cache. */
__attribute__((weak)) unsigned kernel_stack_cache_reclaim(struct physical_page_allocator *allocator)
{ (void)allocator; return 0; }
struct mm_test_actor { struct kernel_task task; unsigned dispatched; };
static _Thread_local struct mm_test_actor actor;
static _Thread_local unsigned actor_id;
#if BOAROS_MAX_CPUS > 1
__attribute__((weak)) void riscv_smp_sync_kernel(uint64_t address,uint64_t size)
{ mm_test_fence(size==BOAROS_PAGE_SIZE?address:UINT64_MAX,0); }
static _Thread_local struct kernel_mm *bound_mm;
static _Thread_local struct kernel_files *bound_files;
#endif
#if defined(FILES_PIPE_CASES) && !defined(FILE_IO_CASES)
struct kernel_scheduler scheduler={.initialized=KERNEL_SCHEDULER_INITIALIZED};
#endif
#ifdef FILE_IO_CASES
static _Thread_local int force_task;
struct kernel_scheduler scheduler={.initialized=KERNEL_SCHEDULER_INITIALIZED};
void *sync_test_current_task(void) { return cpu.current; }
void mm_test_activate_task(void) { force_task=1; cpu.current=&actor.task; }
void scheduler_pi_priority_locked(struct kernel_task *task,unsigned base,unsigned inherited)
{
    /* Hosted file actors have no PI edges or RT priority. Real futex exit
     * still recalculates the empty donation set; an actual PI use is an error. */
    assert(task==&actor.task && !base && !inherited && !task->scheduling.priority &&
           !task->pi_owned && !task->pi_request);
}
void mm_test_finish(void)
{
    struct kernel_io_context *current=kernel_io_context_current();
    assert(!actor.task.io_buffer && !current->locks && !current->user_pins && !current->cache_writes && !cpu.raw_locks);
    if (actor.task.io_scratch_data) {
        assert(!physical_page_release(actor.task.io_scratch_allocator,actor.task.io_scratch_physical_address));
        actor.task.io_scratch_data=0;
    }
    bound_mm=0; bound_files=0; force_task=0; cpu.current=0;
}
#endif
#if BOAROS_MAX_CPUS > 1
void mm_test_bind(struct kernel_mm *mm) {
    bound_mm = mm;
#ifdef FILE_IO_CASES
    actor.task.controlled=!!mm; actor.task.bound_mm_context=!!mm;
    actor.task.mm=mm?*mm:(struct kernel_mm){0};
    cpu.current=mm || force_task?&actor.task:0;
#endif
}
void mm_test_bind_files(struct kernel_files *files) {
    bound_files = files;
#ifdef FILE_IO_CASES
    actor.task.files=files?*files:(struct kernel_files){0};
#endif
}
#ifndef FILE_IO_CASES
enum kernel_task_status kernel_task_files_borrow(struct kernel_task *task, struct kernel_files **files)
{
    if (task!=&actor.task || !bound_mm || !bound_files || !files)
        return KERNEL_TASK_STATUS_INVALID_ARGUMENT;
    *files=bound_files; return KERNEL_TASK_STATUS_OK;
}
enum kernel_task_status kernel_task_mm_borrow(const struct kernel_task *task, const struct kernel_mm **mm)
{
    if (task != &actor.task || !bound_mm || !mm) return KERNEL_TASK_STATUS_INVALID_ARGUMENT;
    *mm = bound_mm; return KERNEL_TASK_STATUS_OK;
}
#endif
#endif
static unsigned parked[16];
/* The host model publishes its configured executors before any mount. */
unsigned mm_test_boot_cpus=BOAROS_MAX_CPUS;
static pthread_once_t domain_once = PTHREAD_ONCE_INIT;
static void initialize_domain(void)
{
    kernel_cpu_set_boot_count(mm_test_boot_cpus);
    kernel_wait_domain_init();
}
unsigned mm_test_parked(unsigned id) { assert(id < 16); return __atomic_load_n(&parked[id], __ATOMIC_ACQUIRE); }
void *sync_test_cpu(void)
{
    cpu.bootstrap_io = mm_test_wrong_owner ? &other_io : &io;
    return &cpu;
}
void mm_test_attach(unsigned id)
{
    kernel_cpu_initialize(&cpu, id, &io);
#if BOAROS_MAX_CPUS > 1
    /* actor_id 区分等待者；CPU 归属由 activity、文件或缓存夹具显式设置。 */
    cpu.logical_id = 0;
#endif
    assert(!pthread_once(&domain_once, initialize_domain));
    assert(id < 16); actor_id = id;
    actor = (struct mm_test_actor){0};
#ifdef FILE_IO_CASES
    force_task=0;
    actor.task.magic=KERNEL_THREAD_MAGIC; actor.task.state=KERNEL_THREAD_STATE_RUNNING;
    actor.task.cpu=&cpu;
    actor.task.tid=(kernel_pid_t)id+1;actor.task.tid_owned=1;
    actor.task.group_leader=&actor.task;actor.task.group_members=1;
#endif
#if BOAROS_MAX_CPUS > 1
    bound_mm = 0;
    bound_files = 0;
#endif
    actor.task.wait.on_cpu = 1;
    kernel_wait_node_init(&actor.task.default_wait_node, &actor.task);
    sync_test_irq = 1;
}
/* 普通MM调用使用bootstrap I/O owner；实际park运行在TLS调度模型中。 */
#ifndef FILE_IO_CASES
void *sync_test_current_task(void) { return kernel_task_current(); }
int kernel_task_has_user_context(const struct kernel_task *task)
{ return task && task->arch.user_mode==1; }
struct kernel_task *kernel_task_current(void)
{
#if BOAROS_MAX_CPUS > 1
    if (bound_mm) return &actor.task;
#endif
    return 0;
}
#endif
#if BOAROS_USER_SMP && !defined(FILE_IO_CASES)
/* An MM operation in this fixture must finish on the calling CPU. */
void mm_test_unavailable(void);
int kernel_scheduler_user_service_active(void)
{
    struct kernel_task *task=kernel_task_current();
    return !cpu.logical_id && task && task->user_service;
}
void kernel_service_scope_begin(struct kernel_service_scope *scope)
{
    assert(!scope->entered);
    if (kernel_task_has_user_context(kernel_task_current()) && !kernel_scheduler_user_service_active())
        mm_test_unavailable();
}
void kernel_service_scope_end(struct kernel_service_scope *scope)
{ assert(!scope->entered); }
#endif
struct kernel_wait_record *kernel_wait_record_of(struct kernel_task *task) { return &task->wait; }
struct kernel_wait_node *kernel_wait_default_node(struct kernel_task *task) { return &task->default_wait_node; }
struct kernel_task *kernel_wait_current_task(void) { return &actor.task; }
int kernel_wait_backend_initialized(void) { return 1; }
int kernel_wait_backend_signal(struct kernel_task *task) { (void)task; return 0; }
/* Dedicated timer/futex fixtures provide their own conversion. These MM/file
 * actors otherwise have no wall-clock wait model. */
__attribute__((weak)) enum kernel_time_status kernel_time_deadline_from_realtime(uint64_t ns,uint64_t *deadline)
{
    (void)ns;(void)deadline;
    assert(!"unopened CLOCK_REALTIME wait in MM host fixture");
    return KERNEL_TIME_STATUS_INVALID_ARGUMENT;
}
uint64_t kernel_wait_backend_time(void)
{
#ifdef WRITE_TARGET_JOURNAL_CLOCK
    return kernel_time_monotonic_ns();
#else
    return 1;
#endif
}
void kernel_wait_backend_commit(struct kernel_task *task, uint64_t deadline, int interruptible)
{
    (void)deadline; (void)interruptible; task->state = KERNEL_THREAD_STATE_BLOCKED;
    __atomic_fetch_add(&parked[actor_id], 1, __ATOMIC_RELEASE);
}
void kernel_wait_backend_notify(struct kernel_task *task, uint32_t reason)
{ (void)reason; task->state = KERNEL_THREAD_STATE_READY; }
void kernel_wait_backend_ready(struct kernel_task *task)
{
    struct mm_test_actor *owner = (struct mm_test_actor *)task;
    __atomic_store_n(&owner->dispatched, 1, __ATOMIC_RELEASE);
}
enum kernel_scheduler_status kernel_wait_backend_switch(struct kernel_task *task)
{
#ifdef WRITE_TARGET_JOURNAL_CLOCK
    uint64_t deadline;
#endif
    {
        KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
        kernel_wait_switch_finish_locked(task);
#ifdef WRITE_TARGET_JOURNAL_CLOCK
        deadline=task->wait.deadline;
#endif
    }
    while (!__atomic_load_n(&actor.dispatched, __ATOMIC_ACQUIRE)) {
#ifdef WRITE_TARGET_JOURNAL_CLOCK
        if (deadline && kernel_wait_backend_time()>=deadline) {
            KERNEL_RAW_SCOPE(guard, &kernel_wait_domain);
            struct kernel_wait_token token={task,kernel_wait_record_generation(&task->wait)};
            (void)kernel_wait_notify_locked(&token,KERNEL_WAIT_TIMEOUT);
        }
#endif
        sched_yield();
    }
    { KERNEL_RAW_SCOPE(guard, &kernel_wait_domain); task->wait.on_cpu = 1;
      task->state=KERNEL_THREAD_STATE_RUNNING; actor.dispatched = 0; }
    return KERNEL_SCHEDULER_STATUS_OK;
}
void kernel_wait_backend_quiesce(void) { sched_yield(); }

#if BOAROS_MAX_CPUS > 1
/* 普通宿主 MM actor 只使用本地翻译；跨 CPU 确认由 activity 夹具接管。 */
__attribute__((weak)) void riscv_smp_sync_user(uint32_t targets, uint64_t address,
                                             uint64_t size, int instructions)
{
    assert(!(targets & ~1U));
    mm_test_fence(size == BOAROS_PAGE_SIZE ? address : UINT64_MAX, 0);
    if (instructions) mm_test_fence(0, 1);
}
__attribute__((weak)) void riscv_smp_sync_instructions(uint32_t targets)
{
    assert(!(targets & ~1U) && kernel_cpu_current()->preempt_depth);
    mm_test_fence(0,1);
}
#endif

__attribute__((weak)) uint64_t kernel_task_current_memlock_limit(void) { return UINT64_MAX; }

/* These fixtures exercise non-MQ consumers. Full MQ fixtures link strong
 * production definitions; an unexpected MQ operation remains a hard failure. */
#include <kernel/mqueue.h>
__attribute__((weak)) void kernel_mqueue_close_fd(struct kernel_open_file_description *f,struct kernel_task *t)
{ (void)f;(void)t;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_close(struct kernel_open_file_description *f)
{ (void)f;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_fs_is_mount(const struct kernel_vfs_mount *m)
{ (void)m;return 0; }
__attribute__((weak)) int kernel_mqueue_fs_open(struct kernel_heap *h,struct kernel_vfs_file *f,uint32_t flags,struct kernel_open_file_description **o)
{ (void)h;(void)f;(void)flags;(void)o;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_stat(struct kernel_open_file_description *f,struct kernel_vfs_stat *s)
{ (void)f;(void)s;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_set_mode(struct kernel_open_file_description *f,uint32_t m)
{ (void)f;(void)m;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_set_owner(struct kernel_open_file_description *f,uint32_t u,uint32_t g)
{ (void)f;(void)u;(void)g;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_name(struct kernel_open_file_description *f,char *b,size_t n)
{ (void)f;(void)b;(void)n;__builtin_trap(); }
__attribute__((weak)) int kernel_mqueue_read(struct kernel_open_file_description *f,uint64_t o,void *b,size_t n,size_t *done)
{ (void)f;(void)o;(void)b;(void)n;(void)done;__builtin_trap(); }
__attribute__((weak)) uint32_t kernel_mqueue_poll(struct kernel_open_file_description *f,uint32_t e,struct kernel_wait_queue **q)
{ (void)f;(void)e;(void)q;__builtin_trap(); }
__attribute__((weak)) void kernel_mqueue_abort(struct kernel_task *t)
{ if(t && t->mqueue_request)__builtin_trap(); }

struct kernel_linux_statfs;
__attribute__((weak)) int kernel_mqueue_statfs(struct kernel_open_file_description *f,struct kernel_linux_statfs *s)
{ (void)f;(void)s;__builtin_trap(); }

__attribute__((weak)) int kernel_mqueue_set_times(struct kernel_open_file_description *f,const struct kernel_vfs_timespec *t)
{ (void)f;(void)t;__builtin_trap(); }

#if BOAROS_MAX_CPUS > 1
enum kernel_scheduler_status kernel_wait_backend_switch_locked(struct kernel_task *task,
    struct kernel_raw_guard *handoff)
{
    assert(handoff && handoff->lock == &kernel_wait_domain);
    kernel_raw_lock_release(handoff);
    return kernel_wait_backend_switch(task);
}
#endif

__attribute__((weak)) int kernel_signal_termination_requested(const struct kernel_task *task)
{ return task && task->terminate_requested; }
