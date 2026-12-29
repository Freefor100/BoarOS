/* 宿主只提供线程执行、时钟与未开放消费者；缓存/VFS/后端均链接生产代码。 */
#include <kernel/scheduler.h>
#include <kernel/cpu.h>
#include <kernel/time.h>
#include <kernel/task.h>
#include <kernel/aio.h>
#include "../../../mm/uaccess_internal.h"
#include <pthread.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#ifdef FILE_IO_CASES
#include "../../../kernel/sched/private.h"
#endif
void mm_test_attach(unsigned);
struct disk_host_thread { pthread_t thread; void (*entry)(void *); void *argument; unsigned cpu; };
static void *run_thread(void *p)
{
    struct disk_host_thread *thread = p;
    mm_test_attach(thread->cpu);
#if BOAROS_MAX_CPUS > 1
    kernel_cpu_current()->logical_id=thread->cpu;
#endif
#ifdef FILE_IO_CASES
    void mm_test_activate_task(void);
    mm_test_activate_task();
#endif
    thread->entry(thread->argument);
#ifdef FILE_IO_CASES
    void mm_test_finish(void);
    mm_test_finish();
#endif
    return 0;
}
enum kernel_scheduler_status kernel_thread_create_joinable_worker(
    void (*entry)(void *), void *arg, struct kernel_thread_join *join, unsigned cpu)
{
    struct disk_host_thread *t = calloc(1, sizeof(*t));
    if (!t) return KERNEL_SCHEDULER_STATUS_NO_MEMORY;
    t->entry = entry; t->argument = arg; t->cpu=cpu;
    if (pthread_create(&t->thread, 0, run_thread, t)) { free(t); return KERNEL_SCHEDULER_STATUS_NO_MEMORY; }
    join->task = (struct kernel_task *)t;
    return KERNEL_SCHEDULER_STATUS_OK;
}
#if BOAROS_USER_SMP
enum kernel_scheduler_status kernel_thread_create_joinable_mask(
    void (*entry)(void *), void *arg, struct kernel_thread_join *join, uint32_t mask)
{
    if (!join || !mask || mask & ~((1U << kernel_cpu_get_boot_count()) - 1U))
        return KERNEL_SCHEDULER_STATUS_INVALID_ARGUMENT;
    return kernel_thread_create_joinable_worker(entry,arg,join,(unsigned)__builtin_ctz(mask));
}
#endif
enum kernel_scheduler_status kernel_thread_create_joinable(
    void (*entry)(void *), void *arg, struct kernel_thread_join *join)
{ return kernel_thread_create_joinable_worker(entry,arg,join,0); }
void kernel_thread_join(struct kernel_thread_join *join)
{
    struct disk_host_thread *t = (void *)join->task;
    if (!t) return;
    if (pthread_join(t->thread, 0)) abort();
    free(t); join->task = 0;
}
#ifndef FILE_IO_CASES
int kernel_scheduler_can_sleep(void) { return 1; }
#endif
int riscv_plic_in_interrupt(void) { return 0; }
#if BOAROS_MAX_CPUS > 1
void kernel_assert_service_context(void)
{
    if (kernel_cpu_current()->logical_id) abort();
#ifdef FILE_IO_CASES
    if (kernel_cpu_current()->current && kernel_cpu_current()->current->controlled) abort();
#endif
}
/* 宿主park直接向pthread发布dispatch；没有客户机IPI设备。 */
void kernel_cpu_flush_notifications(void) {}
#endif
void kernel_thread_yield(void) { sched_yield(); }
enum kernel_scheduler_status kernel_scheduler_yield_current(void)
{ if (arch_interrupt_is_enabled()) return KERNEL_SCHEDULER_STATUS_INVALID_STATE;
  sched_yield(); return KERNEL_SCHEDULER_STATUS_OK; }
uint32_t kernel_time_is_initialized(void) { return 1; }
uint64_t kernel_time_monotonic_ns(void)
{
    struct timespec t; if (clock_gettime(CLOCK_MONOTONIC, &t)) abort();
    return (uint64_t)t.tv_sec * 1000000000U + t.tv_nsec;
}
#if defined(FILES_PIPE_CASES) && !defined(FILE_IO_CASES)
__attribute__((weak)) enum kernel_time_status kernel_time_deadline_from_monotonic(uint64_t ns,uint64_t *deadline)
{ *deadline=ns;return KERNEL_TIME_STATUS_OK; }
#endif
/* The host deadline model uses nanoseconds as its architecture tick unit. */
uint64_t riscv_time_read(void) { return kernel_time_monotonic_ns(); }
uint64_t kernel_time_realtime_ns(void)
{
    struct timespec t; if (clock_gettime(CLOCK_REALTIME, &t)) abort();
    return (uint64_t)t.tv_sec * 1000000000U + t.tv_nsec;
}
__attribute__((weak)) uint64_t kernel_time_coarse_realtime_ns(void) { return kernel_time_realtime_ns(); }
__attribute__((weak)) int64_t kernel_time_coarse_realtime_second(void)
{ return (int64_t)(kernel_time_coarse_realtime_ns()/UINT64_C(1000000000)); }
__attribute__((weak)) int kernel_time_coarse_realtime_split(int64_t *seconds, uint32_t *nanoseconds, uint32_t *epoch_gen)
{
    uint64_t ns = kernel_time_coarse_realtime_ns();
    *seconds = (int64_t)(ns / UINT64_C(1000000000));
    *nanoseconds = (uint32_t)(ns % UINT64_C(1000000000));
    if (epoch_gen) *epoch_gen = 1U;
    return 1;
}
void kernel_console_putc(char c) { fputc(c, stderr); }
#ifndef FILE_IO_CASES
__attribute__((weak)) uint64_t kernel_task_current_stack_limit(void) { return UINT64_MAX; }
#include <kernel/rlimit.h>
__attribute__((weak)) void kernel_task_current_memory_limits(struct kernel_memory_limits *out)
{ *out = (struct kernel_memory_limits){UINT64_MAX, UINT64_MAX, UINT64_MAX}; }
#endif
static void excluded(void) { fputs("unopened consumer reached\n", stderr); abort(); }
#ifdef CACHE_MM_CASES
int kernel_aio_ring_move(struct kernel_mm *mm,struct kernel_memory_object *object,
    uint64_t old_address,uint64_t new_address)
{
    (void)mm; (void)object; (void)old_address; (void)new_address;
    excluded();
    __builtin_unreachable();
}
#endif
#if BOAROS_USER_SMP && !defined(FILE_IO_CASES)
void mm_test_unavailable(void) { excluded(); }
#endif
#define EXCLUDED(name) void name(void) { excluded(); }
EXCLUDED(kernel_event_fd_close)
EXCLUDED(kernel_pidfd_close)
EXCLUDED(kernel_pidfd_inode)
#if !defined(FILE_IO_CASES) && !defined(CACHE_MM_CASES)
/* 此缓存fixture仅接纳内核来源；MM/uaccess组合由CACHE_MM_CASES链接真实实现。 */
enum kernel_uaccess_status kernel_uaccess_pin_user_page(struct kernel_mm *mm,
    uint64_t address,uint32_t access,struct kernel_mm_user_pin *pin)
{ (void)mm; (void)address; (void)access; (void)pin; excluded(); return KERNEL_UACCESS_STATUS_STATE; }
enum kernel_mm_status kernel_mm_pin_user_page(const struct kernel_mm *mm,
    uint64_t address,uint32_t access,struct kernel_mm_user_pin *pin)
{ (void)mm; (void)address; (void)access; (void)pin; excluded(); return KERNEL_MM_STATUS_STATE; }
void kernel_mm_unpin_user_page(struct kernel_mm_user_pin *pin)
{ (void)pin; excluded(); }
enum kernel_uaccess_status kernel_uaccess_pin_user_pair(struct kernel_mm *mm,
    uint64_t first,uint64_t second,uint32_t access,struct kernel_mm_user_pin pins[2],unsigned *count)
{ (void)mm; (void)first; (void)second; (void)access; (void)pins; (void)count; excluded(); return KERNEL_UACCESS_STATUS_STATE; }
enum kernel_mm_status kernel_mm_pin_user_pair(const struct kernel_mm *mm,
    uint64_t first,uint64_t second,uint32_t access,struct kernel_mm_user_pin pins[2],unsigned *count)
{ (void)mm; (void)first; (void)second; (void)access; (void)pins; (void)count; excluded(); return KERNEL_MM_STATUS_STATE; }
void kernel_mm_unpin_user_pair(struct kernel_mm_user_pin pins[2])
{ (void)pins; excluded(); }
#if BOAROS_USER_SMP
unsigned kernel_mm_try_pin_user_read_batch(const struct kernel_mm *mm,uint64_t first,
    unsigned count,struct kernel_mm_user_pin *pins)
{ (void)mm; (void)first; (void)count; (void)pins; excluded(); return 0; }
void kernel_mm_unpin_user_read_batch(struct kernel_mm_user_pin *pins,unsigned count)
{ (void)pins; (void)count; excluded(); }
enum kernel_task_status kernel_task_io_buffer_acquire(struct kernel_task_io_buffer *buffer,
    struct physical_page_allocator *allocator)
{ (void)buffer; (void)allocator; excluded(); __builtin_unreachable(); }
void kernel_task_io_buffer_release(struct kernel_task_io_buffer *buffer)
{ (void)buffer; excluded(); }
#endif
#endif
#ifndef MADVISE_REMOVE_CASES
struct kernel_shm_attachment;
EXCLUDED(kernel_shm_attachment_close)
void kernel_shm_attachment_close_for_task(struct kernel_shm_attachment *attachment,
                                          const struct kernel_task *task)
{ (void)attachment; (void)task; excluded(); }
EXCLUDED(kernel_shm_attachment_open)
EXCLUDED(kernel_shm_attachment_acquire)
EXCLUDED(kernel_shm_attachment_create)
void kernel_shm_attachment_release(struct kernel_shm_attachment **owner)
{ if (owner && *owner) excluded(); }
#endif
#ifndef MM_TEST_ELF_SOURCE
EXCLUDED(kernel_elf64_source_release)
EXCLUDED(kernel_elf64_source_acquire)
EXCLUDED(kernel_elf64_source_page)
EXCLUDED(kernel_elf64_source_acquire_ready)
EXCLUDED(kernel_elf64_source_file)
EXCLUDED(kernel_elf64_source_run_count)
EXCLUDED(kernel_elf64_source_run_at)
#endif
#if BOAROS_MAX_CPUS == 1
EXCLUDED(kernel_task_mm_borrow)
#endif
void mm_test_fence(uint64_t address, int instructions)
{ (void)address; (void)instructions; __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#if BOAROS_MAX_CPUS > 1
void riscv_smp_sync_user(uint32_t targets,uint64_t address,uint64_t size,int instructions)
{ (void)targets; (void)size; mm_test_fence(address,instructions); }
#endif
#if !defined(FILE_IO_CASES) || defined(ACCESS_CASES)
EXCLUDED(kernel_epoll_notify_file_release)
EXCLUDED(kernel_epoll_destroy)
EXCLUDED(kernel_socket_destroy)
EXCLUDED(kernel_socket_is_unix)
EXCLUDED(kernel_socket_rights_changed)
#endif
#ifndef FILES_PIPE_CASES
EXCLUDED(kernel_pipe_release_endpoint)
EXCLUDED(kernel_pipe_destroy)
#endif
EXCLUDED(kernel_bpf_mmap_page)
