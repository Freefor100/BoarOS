#include <arch/mmu.h>
#include <arch/aarch64/switch.h>
#include <arch/aarch64/user.h>
#include <arch/context.h>
#include <kernel/elf64.h>
#include <kernel/mm_leaf.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <platform/aarch64_virt.h>

extern unsigned char aarch64_test_elf_start[], aarch64_test_elf_end[];
extern unsigned char __kernel_image_start[], __kernel_start[];

static const uint64_t stack_top = AARCH64_USER_TOP - BOAROS_PAGE_SIZE;

static void *map_zeroed_page(struct arch_mmu_user_space *space, uint64_t at, uint32_t permissions)
{
    struct kernel_mm_leaf leaf;
    if (arch_mmu_user_map_zeroed_page(space, at, permissions) ||
        arch_mmu_user_leaf_snapshot(space, at, &leaf)) return NULL;
    return aarch64_direct_pointer(leaf.physical_address);
}

static int load_image(struct arch_mmu_user_space *space, const struct kernel_elf64_image *image,
                      struct aarch64_user_frame *frame)
{
    int contains_entry = 0;
    for (uint16_t i = 0; i < image->header.program_header_count; i++) {
        struct kernel_elf64_program_header segment;
        if (kernel_elf64_read_program_header(image, i, &segment)) return 0;
        if (segment.type != KERNEL_ELF64_PROGRAM_LOAD || !segment.memory_size) continue;
        uint64_t base = segment.virtual_address;
        if ((base & BOAROS_PAGE_MASK) || base >= stack_top - 2 * BOAROS_PAGE_SIZE ||
            segment.memory_size > stack_top - 2 * BOAROS_PAGE_SIZE - base) return 0;
        uint32_t permissions = ARCH_MMU_READ;
        if (segment.flags & KERNEL_ELF64_FLAG_EXECUTE) permissions |= ARCH_MMU_EXECUTE;
        if (segment.flags & KERNEL_ELF64_FLAG_WRITE) permissions |= ARCH_MMU_WRITE;
        if ((permissions & ARCH_MMU_EXECUTE) &&
            image->header.entry >= base && image->header.entry - base < segment.file_size)
            contains_entry = 1;
        for (uint64_t offset = 0; offset < segment.memory_size; offset += BOAROS_PAGE_SIZE) {
            void *page = map_zeroed_page(space, base + offset, permissions);
            if (!page) return 0;
            if (offset < segment.file_size) {
                size_t bytes = segment.file_size - offset;
                if (bytes > BOAROS_PAGE_SIZE) bytes = BOAROS_PAGE_SIZE;
                if (kernel_read_source_read_exact(&image->source, segment.offset + offset, page, bytes))
                    return 0;
            }
            if (permissions & ARCH_MMU_EXECUTE) aarch64_user_sync_code(page, BOAROS_PAGE_SIZE);
        }
    }
    if (!contains_entry ||
        !map_zeroed_page(space, stack_top - BOAROS_PAGE_SIZE, ARCH_MMU_READ | ARCH_MMU_WRITE))
        return 0;
    *frame = (struct aarch64_user_frame){.pc = image->header.entry, .sp = stack_top, .tls = 0x234};
    return 1;
}

static int exchange(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                    struct aarch64_fpsimd_state *fpsimd)
{
    struct kernel_syscall_request request;
    uint64_t lower, upper, returned_lower, returned_upper;
    __asm__ volatile("mrs %0, ttbr0_el1\n\tmrs %1, ttbr1_el1" : "=r"(lower), "=r"(upper));
    aarch64_user_resume(frame, space->root_address, fpsimd);
    __asm__ volatile("mrs %0, ttbr0_el1\n\tmrs %1, ttbr1_el1" : "=r"(returned_lower), "=r"(returned_upper));
    if (lower != returned_lower || upper != returned_upper || space->root_address == upper ||
        !aarch64_user_syscall_request(frame, &request) || request.number != 0x10 ||
        request.arguments[0] != 0x123 || request.user_sp != stack_top - 16 ||
        request.instruction_pointer != frame->pc || frame->x[28] != 0x456 ||
        frame->tls != 0x234) return 0;
    for (unsigned i = 1; i < KERNEL_SYSCALL_ARGUMENT_COUNT; i++)
        if (request.arguments[i] != i) return 0;
    frame->x[0] = 0x567;
    return 1;
}

static int check_faults(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                        struct aarch64_fpsimd_state *fpsimd, uint64_t entry)
{
    enum { INSTRUCTION_ABORT = 0x20, DATA_ABORT = 0x24, SVC64 = 0x15 };
    enum { PERMISSION_LEVEL3 = 0xf, TRANSLATION_LEVEL3 = 7, WRITE = 1U << 6 };
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (frame->esr >> 26 != DATA_ABORT || (frame->esr & 0x7f) != (WRITE | PERMISSION_LEVEL3) ||
        frame->far != entry) return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (frame->esr >> 26 != DATA_ABORT || (frame->esr & 0x7f) != PERMISSION_LEVEL3 ||
        frame->far != (uintptr_t)__kernel_start) return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (frame->esr >> 26 != DATA_ABORT || (frame->esr & 0x7f) != TRANSLATION_LEVEL3 ||
        frame->far != stack_top - BOAROS_PAGE_SIZE - 8) return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (frame->esr >> 26 != INSTRUCTION_ABORT || (frame->esr & 0x3f) != PERMISSION_LEVEL3 ||
        frame->far != frame->x[19]) return 0;
    frame->pc = frame->x[4];
    aarch64_user_resume(frame, space->root_address, fpsimd);
    return frame->esr >> 26 == SVC64 && frame->x[8] == 0x30;
}

static int is_syscall(const struct aarch64_user_frame *frame, uint64_t number)
{
    return (frame->esr >> 26) == 0x15 && frame->x[8] == number;
}

static int data_abort(const struct aarch64_user_frame *frame, uint64_t address, unsigned cause)
{
    return (frame->esr >> 26) == 0x24 && (frame->esr & 0x7f) == cause && frame->far == address;
}

static int check_live_leaf(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                           struct aarch64_fpsimd_state *fpsimd)
{
    const uint32_t read_write = ARCH_MMU_READ | ARCH_MMU_WRITE;
    uint64_t address = frame->x[9];
    struct kernel_mm_leaf first, current;
    if (arch_mmu_user_space_destroy(space) != ARCH_MMU_STATUS_STATE ||
        arch_mmu_user_leaf_snapshot(space, address + 7, &first) ||
        first.virtual_address != address || first.permissions != (read_write | ARCH_MMU_USER))
        return 0;

    /* Keep this root installed from the warm read through all updates. */
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (!is_syscall(frame, 0x31) || arch_mmu_user_protect_resident_page(space, address, ARCH_MMU_READ))
        return 0;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (!data_abort(frame, address, 0x40 | 0x0f)) return 0;
    frame->pc += 4;

    if (arch_mmu_user_protect_resident_page(space, address, 0) ||
        arch_mmu_user_leaf_snapshot(space, address, &current) ||
        current.permissions || current.physical_address != first.physical_address)
        return 0;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (!data_abort(frame, address, 7) || arch_mmu_user_protect_resident_page(space, address, read_write))
        return 0;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (!is_syscall(frame, 0x32)) return 0;

    uint64_t pages = physical_page_available(space->allocator);
    if (aarch64_user_page_unmap(space, address) ||
        arch_mmu_user_leaf_snapshot(space, address, &current) != ARCH_MMU_STATUS_NOT_MAPPED ||
        physical_page_available(space->allocator) != pages + 1) return 0;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    if (!data_abort(frame, address, 7) ||
        arch_mmu_user_map_zeroed_page(space, address, read_write) ||
        arch_mmu_user_map_zeroed_page(space, address, read_write) != ARCH_MMU_STATUS_CONFLICT ||
        physical_page_available(space->allocator) != pages) return 0;
    aarch64_user_resume(frame, space->root_address, fpsimd);
    return is_syscall(frame, 0x33);
}

struct user_test {
    struct arch_mmu_user_space space;
    struct aarch64_user_frame frame;
    struct aarch64_fpsimd_state fpsimd;
    struct arch_switch_context worker;
    struct arch_switch_context *boot;
    uint64_t stack, entry;
    int exchanged, passed;
};

static void run_on_kernel_stack(void *arg)
{
    struct user_test *test = arg;
    uintptr_t sp = arch_current_stack();
    uintptr_t stack = (uintptr_t)aarch64_direct_pointer(test->stack);
    volatile uint64_t cookie = test->stack;
    if (sp >= stack && sp < stack + BOAROS_PAGE_SIZE)
        test->exchanged = exchange(&test->space, &test->frame, &test->fpsimd);
    aarch64_kernel_context_switch(&test->worker, test->boot);
    test->passed = test->exchanged && cookie == test->stack &&
        check_faults(&test->space, &test->frame, &test->fpsimd, test->entry);
    if (test->passed) {
        uint64_t previous = arch_mmu_current_context();
        if (arch_mmu_switch_context(test->space.root_address)) __builtin_trap();
        test->passed = check_live_leaf(&test->space, &test->frame, &test->fpsimd);
        if (arch_mmu_switch_context(previous)) __builtin_trap();
    }
    aarch64_kernel_context_switch(&test->worker, test->boot);
    __builtin_trap();
}

static int prepare_worker(struct user_test *test, struct physical_page_allocator *allocator,
                          const struct kernel_elf64_image *image, struct arch_switch_context *boot,
                          unsigned seed)
{
    if (!aarch64_user_space_create(allocator, &test->space) ||
        !load_image(&test->space, image, &test->frame) ||
        physical_page_allocate(allocator, &test->stack) != PHYSICAL_PAGE_STATUS_OK)
        return 0;
    test->boot = boot;
    test->entry = image->header.entry;
    uint64_t former_alias = aarch64_direct_physical(__kernel_image_start);
    uint64_t *page = map_zeroed_page(&test->space, former_alias, ARCH_MMU_READ | ARCH_MMU_WRITE);
    if (!page) return 0;
    *page = seed;
    test->frame.x[6] = seed;
    test->frame.x[7] = (uintptr_t)__kernel_start;
    test->frame.x[9] = former_alias;
    aarch64_kernel_context_prepare(&test->worker,
                                   (uintptr_t)aarch64_direct_pointer(test->stack) + BOAROS_PAGE_SIZE,
                                   run_on_kernel_stack, test);
    return 1;
}

static void release_worker(struct user_test *test, struct physical_page_allocator *allocator)
{
    aarch64_user_forget_fpsimd(&test->fpsimd);
    if (test->space.root_address && arch_mmu_user_space_destroy(&test->space)) __builtin_trap();
    if (test->stack && physical_page_release(allocator, test->stack) != PHYSICAL_PAGE_STATUS_OK)
        __builtin_trap();
}

int aarch64_test_user(struct physical_page_allocator *allocator)
{
    struct kernel_read_source source;
    struct kernel_elf64_image image;
    size_t size = aarch64_test_elf_end - aarch64_test_elf_start;
    if (kernel_read_source_from_memory(aarch64_test_elf_start, size, &source) ||
        kernel_elf64_open(&source, &image) || image.header.machine != KERNEL_ELF64_MACHINE_AARCH64 ||
        image.header.type != KERNEL_ELF64_TYPE_EXECUTABLE) return 0;

    struct user_test first = {0}, second = {0};
    struct arch_switch_context boot;
    uint64_t pages = physical_page_available(allocator);
    if (prepare_worker(&first, allocator, &image, &boot, 0x61) &&
        prepare_worker(&second, allocator, &image, &boot, 0x72)) {
        aarch64_kernel_context_switch(&boot, &first.worker);
        aarch64_kernel_context_switch(&boot, &second.worker);
        aarch64_kernel_context_switch(&boot, &first.worker);
        aarch64_kernel_context_switch(&boot, &second.worker);
    }
    release_worker(&second, allocator);
    release_worker(&first, allocator);
    if (!first.passed || !second.passed || pages != physical_page_available(allocator)) return 0;

    aarch64_virt_puts("AArch64 EL0 ELF, split roots, live mapping changes, syscall frame, stack and FP/SIMD passed\n");
    return 1;
}
