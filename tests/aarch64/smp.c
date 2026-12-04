#include <arch/aarch64/mmu.h>
#include <arch/aarch64/smp.h>
#include <arch/timer.h>
#include <kernel/physical_page.h>
#include <kernel/scheduler.h>
#include <kernel/task_state.h>
#include <kernel/wait_internal.h>

struct smp_test {
    struct kernel_wait_queue timeout_queue, release_queue;
    volatile const uint64_t *mapping;
    uint32_t frequency;
    unsigned released, completed, errors;
};

enum { OLD_VALUE = 0x4150, NEW_VALUE = 0x544c42 };

struct smp_worker {
    struct smp_test *test;
    unsigned logical;
};

static void worker(void *argument)
{
    struct smp_worker *job = argument;
    struct smp_test *test = job->test;
    struct kernel_cpu *cpu = kernel_cpu_current();
    uint64_t affinity;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(affinity));
    unsigned bit = 1U << job->logical;
    uintptr_t irq = arch_interrupt_save();
    uint64_t deadline = arch_time_read() + test->frequency / 100;
    enum kernel_wait_wake_reason reason;
    if (cpu->logical_id != job->logical || (affinity & AARCH64_MPIDR_AFFINITY) != cpu->hardware_id ||
        KERNEL_WAIT_RECHECK(&test->timeout_queue, deadline, 0, &reason, 1) ||
        reason != KERNEL_WAIT_TIMEOUT || (int64_t)(arch_time_read() - deadline) < 0)
        __atomic_fetch_or(&test->errors, bit, __ATOMIC_RELAXED);
    if (*test->mapping != OLD_VALUE) __atomic_fetch_or(&test->errors, bit, __ATOMIC_RELAXED);

    deadline = arch_time_read() + (uint64_t)test->frequency * 5;
    if (KERNEL_WAIT_RECHECK(&test->release_queue, deadline, 0, &reason,
            !__atomic_load_n(&test->released, __ATOMIC_ACQUIRE)) ||
        reason != KERNEL_WAIT_WOKEN || !__atomic_load_n(&test->released, __ATOMIC_ACQUIRE) ||
        kernel_cpu_current() != cpu || *test->mapping != NEW_VALUE)
        __atomic_fetch_or(&test->errors, bit, __ATOMIC_RELAXED);
    __atomic_fetch_or(&test->completed, bit, __ATOMIC_RELEASE);
    arch_interrupt_restore(irq);
}

static int workers_parked(const struct smp_test *test, const struct kernel_thread_join *joins, unsigned count)
{
    if (kernel_wait_queue_registrations(&test->release_queue) != count) return 0;
    for (unsigned i = 0; i < count; ++i)
        if (kernel_wait_record_phase(&joins[i].task->wait) != KERNEL_WAIT_COMMITTED) return 0;
    return 1;
}

int aarch64_test_smp(struct physical_page_allocator *allocator, uint32_t frequency)
{
    unsigned count = kernel_cpu_get_boot_count();
    /* The scheduler allocates stacks from the low end. This last slot has
     * no stack owner and lets every worker warm precisely the same address. */
    uintptr_t address = AARCH64_KERNEL_STACK_WINDOW_BASE + BOAROS_PAGE_SIZE +
        (AARCH64_KERNEL_STACK_WINDOW_SIZE / AARCH64_KERNEL_STACK_SLOT_SIZE - 1) *
        AARCH64_KERNEL_STACK_SLOT_SIZE;
    uint64_t old_page, new_page;
    if (physical_page_allocate_order(allocator, KERNEL_STACK_ORDER, &old_page)) return 3;
    if (physical_page_allocate_order(allocator, KERNEL_STACK_ORDER, &new_page)) {
        if (physical_page_release_order(allocator, old_page, KERNEL_STACK_ORDER)) __builtin_trap();
        return 3;
    }
    *(uint64_t *)aarch64_direct_pointer(old_page) = OLD_VALUE;
    *(uint64_t *)aarch64_direct_pointer(new_page) = NEW_VALUE;
    if (arch_mmu_kernel_window_map_pages(allocator, address, old_page, KERNEL_STACK_PAGES)) __builtin_trap();
    struct smp_test test = {.frequency = frequency, .mapping = (void *)address};
    struct smp_worker workers[BOAROS_MAX_CPUS - 1];
    struct kernel_thread_join joins[BOAROS_MAX_CPUS - 1] = {0};
    kernel_wait_queue_init(&test.timeout_queue);
    kernel_wait_queue_init(&test.release_queue);
    unsigned started = 0;
    for (unsigned logical = 1; logical < count; ++logical) {
        workers[logical - 1] = (struct smp_worker){&test, logical};
        if (kernel_thread_create_joinable_worker(worker, &workers[logical - 1], &joins[logical - 1], logical))
            break;
        ++started;
    }
    uint64_t deadline = arch_time_read() + (uint64_t)frequency * 3;
    while (!workers_parked(&test, joins, started) &&
           (int64_t)(arch_time_read() - deadline) < 0) arch_cpu_wait();
    int parked = workers_parked(&test, joins, started);
    if (arch_mmu_kernel_window_unmap_pages(allocator, address, KERNEL_STACK_PAGES) ||
        arch_mmu_kernel_window_map_pages(allocator, address, new_page, KERNEL_STACK_PAGES)) __builtin_trap();
    uintptr_t irq = arch_interrupt_save();
    __atomic_store_n(&test.released, 1, __ATOMIC_RELEASE);
    if (kernel_wait_queue_wake_all(&test.release_queue)) __builtin_trap();
    arch_interrupt_restore(irq);
    for (unsigned i = 0; i < started; ++i) kernel_thread_join(&joins[i]);
    if (arch_mmu_kernel_window_unmap_pages(allocator, address, KERNEL_STACK_PAGES) ||
        physical_page_release_order(allocator, new_page, KERNEL_STACK_ORDER) ||
        physical_page_release_order(allocator, old_page, KERNEL_STACK_ORDER)) __builtin_trap();
    if (kernel_wait_queue_close(&test.timeout_queue) || kernel_wait_queue_close(&test.release_queue) ||
        kernel_wait_queue_destroy(&test.timeout_queue) || kernel_wait_queue_destroy(&test.release_queue)) return 1;
    if (started != count - 1 || !parked) return 2;
    if (test.errors || test.completed != ((1U << count) - 2U)) return 0x100 | test.errors;
    return 0;
}
