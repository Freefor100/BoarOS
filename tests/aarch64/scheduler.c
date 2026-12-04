#include <arch/context.h>
#include <arch/mmu.h>
#include <arch/aarch64/user.h>
#include <kernel/heap.h>
#include <kernel/irq.h>
#include <kernel/mm_backend.h>
#include <kernel/physical_page.h>
#include <kernel/scheduler.h>
#include <kernel/task.h>
#include <kernel/time.h>

extern unsigned char __boot_stack_bottom[], __boot_stack_top[];

struct worker_check {
    struct kernel_task *task;
    unsigned passes;
};

static void check_worker(void *argument)
{
    struct worker_check *check = argument;
    uintptr_t stack = arch_current_stack();
    check->task = kernel_task_current();
    if (!check->task || check->task != arch_current_thread_get() || !arch_interrupt_is_enabled() ||
        stack < AARCH64_KERNEL_STACK_WINDOW_BASE ||
        stack - AARCH64_KERNEL_STACK_WINDOW_BASE >= AARCH64_KERNEL_STACK_WINDOW_SIZE)
        return;
    check->passes = 1;
    KERNEL_IRQ_SCOPE(irq);
    if (kernel_scheduler_yield_current() == KERNEL_SCHEDULER_STATUS_OK &&
        check->task == kernel_task_current() && check->task == arch_current_thread_get())
        check->passes = 2;
}

static int heap_physical(const void *pointer, uint64_t *physical)
{
    *physical = aarch64_direct_physical(pointer);
    return 1;
}

static int resolve_test_fault(struct kernel_mm *mm, const struct aarch64_user_frame *frame,
                              uint64_t address, uint32_t access)
{
    uint64_t reported;
    uint32_t operation;
    return aarch64_user_fault_request(frame, &reported, &operation) &&
        reported == address && operation == access &&
        kernel_mm_resolve_user_fault(mm, reported, operation) == KERNEL_MM_STATUS_OK;
}

static int check_user_mm(struct physical_page_allocator *allocator)
{
    static const uint32_t program[] = {
        0xf9400001, /* ldr x1, [x0] */
        0xd4000001, /* svc #0 */
        0xf9000002, /* str x2, [x0] */
        0xf9400001, /* ldr x1, [x0] */
        0xd4000001, /* svc #0 */
    };
    const uint64_t code = 0x10000, data = 0x20000, value = 0x5511;
    struct arch_mmu_user_space space = {0};
    struct kernel_mm parent = {0}, child = {0};
    struct kernel_heap heap;
    if (kernel_heap_init(&heap, allocator, heap_physical) ||
        arch_mmu_user_space_init(&space, allocator, aarch64_kernel_page_table()) ||
        arch_mmu_user_map_zeroed_page(&space, code, ARCH_MMU_READ | ARCH_MMU_EXECUTE) ||
        arch_mmu_user_space_populate(&space, code, program, sizeof(program)) ||
        kernel_mm_create(&parent, &space) || kernel_mm_vma_enable(&parent, &heap) ||
        kernel_mm_vma_insert_anon(&parent, data, data + BOAROS_PAGE_SIZE, KERNEL_MM_READ | KERNEL_MM_WRITE,
            KERNEL_VMA_ROLE_MMAP, KERNEL_VMA_FAULT_DEMAND_ZERO)) return 1;
    uint64_t root;
    if (kernel_mm_context(&parent, &root)) return 2;
    struct aarch64_user_frame frame = {.pc = code, .x = {data, 1, value}};
    struct aarch64_fpsimd_state fpsimd = {0};
    aarch64_user_resume(&frame, root, &fpsimd);
    if (!resolve_test_fault(&parent, &frame, data, ARCH_MMU_READ)) return 3;
    aarch64_user_resume(&frame, root, &fpsimd);
    if (frame.esr >> 26 != 0x15 || frame.x[1] || kernel_mm_fork(&child, &parent)) return 4;

    aarch64_user_resume(&frame, root, &fpsimd);
    if (!resolve_test_fault(&parent, &frame, data, ARCH_MMU_WRITE)) return 5;
    aarch64_user_resume(&frame, root, &fpsimd);
    if (frame.esr >> 26 != 0x15 || frame.x[1] != value || kernel_mm_context(&child, &root)) return 6;
    frame.pc = code;
    aarch64_user_resume(&frame, root, &fpsimd);
    aarch64_user_forget_fpsimd(&fpsimd);
    if (frame.esr >> 26 != 0x15 || frame.x[1] || kernel_mm_release(&child) ||
        kernel_mm_release(&parent)) return 7;
    return 0;
}

int aarch64_test_scheduler(struct physical_page_allocator *allocator, uint32_t frequency)
{
    if (kernel_time_init(frequency, NULL) != KERNEL_TIME_STATUS_OK ||
        kernel_scheduler_init(allocator, (uintptr_t)__boot_stack_bottom, (uintptr_t)__boot_stack_top))
        return 1;
    uint64_t available = physical_page_available(allocator);
    struct worker_check first = {0}, second = {0};
    if (kernel_thread_create(check_worker, &first) || kernel_thread_create(check_worker, &second)) return 2;
    struct kernel_task *idle = kernel_task_current();
    for (unsigned turn = 0; turn < 4 && (first.passes < 2 || second.passes < 2); ++turn) {
        enum kernel_scheduler_status status = kernel_scheduler_yield_current();
        if (status) return 0x100 + status;
        if (idle != arch_current_thread_get()) return 0x200;
    }
    if (first.passes != 2 || second.passes != 2 || first.task == second.task)
        return 0x300 + 16 * first.passes + second.passes;
    for (unsigned i = 0; i < 2; ++i) {
        struct kernel_thread_completion completion;
        if (kernel_scheduler_reap_one(&completion) || completion.kind != KERNEL_THREAD_KIND_KERNEL ||
            completion.reason != KERNEL_THREAD_EXIT_RETURNED) return 4;
    }
    if (physical_page_available(allocator) != available) return 5;
    int mm = check_user_mm(allocator);
    if (mm) return 0x400 + mm;
    physical_page_drain_base_spares(allocator);
    return physical_page_available(allocator) == available ? 0 : 6;
}
