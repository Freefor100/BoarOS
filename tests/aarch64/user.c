#include <arch/mmu.h>
#include <arch/aarch64/switch.h>
#include <arch/aarch64/uaccess.h>
#include <arch/aarch64/user.h>
#include <arch/context.h>
#include <arch/elf.h>
#include <kernel/elf64.h>
#include <kernel/memory_cgroup.h>
#include <kernel/mm_leaf.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/raw_lock.h>
#include <platform/aarch64_virt.h>
#include <string.h>

extern unsigned char aarch64_test_elf_start[], aarch64_test_elf_end[];
extern unsigned char __kernel_image_start[], __kernel_start[];
int aarch64_test_mte_pages(struct physical_page_allocator *);
int aarch64_test_gcs_pages(struct physical_page_allocator *);

static const uint64_t stack_top = AARCH64_USER_TOP - BOAROS_PAGE_SIZE;

/* The standalone page-table test never attaches pages to a memory cgroup. */
struct kernel_cgroup *kernel_cgroup_get(struct kernel_cgroup *group)
{
    if (group) __builtin_trap();
    return NULL;
}

void kernel_cgroup_memory_adjust(struct kernel_cgroup *group, enum kernel_memory_class type, int64_t pages)
{
    (void)type;(void)pages;
    if (group) __builtin_trap();
}

void kernel_cgroup_memory_release(struct kernel_cgroup *group, uint64_t pages, enum kernel_memory_class type)
{
    (void)type;
    (void)pages;
    if (group) __builtin_trap();
}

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
        for (uint64_t offset = 0; offset < segment.memory_size; offset += BOAROS_PAGE_SIZE)
            if (arch_mmu_user_map_zeroed_page(space, base + offset, permissions)) return 0;
        if (segment.offset > image->source.size || segment.file_size > image->source.size - segment.offset)
            return 0;
        if (segment.file_size && arch_mmu_user_space_populate(space, base,
                aarch64_test_elf_start + segment.offset, segment.file_size))
            return 0;
    }
    if (!contains_entry ||
        !map_zeroed_page(space, stack_top - BOAROS_PAGE_SIZE, ARCH_MMU_READ | ARCH_MMU_WRITE))
        return 0;
    *frame = (struct aarch64_user_frame){.pc = image->header.entry, .sp = stack_top, .tls = 0x234};
    return 1;
}

static uint64_t test_context(const struct arch_mmu_user_space *space)
{
    uint64_t context;
    if (arch_mmu_user_space_context(space, &context)) __builtin_trap();
    return context;
}

static int exchange(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                    struct aarch64_fpsimd_state *fpsimd)
{
    struct kernel_syscall_request request;
    uint64_t lower, upper, returned_lower, returned_upper;
    __asm__ volatile("mrs %0, ttbr0_el1\n\tmrs %1, ttbr1_el1" : "=r"(lower), "=r"(upper));
    aarch64_user_resume(frame, test_context(space), fpsimd);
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

static int page_fault(const struct aarch64_user_frame *frame, uint64_t address, uint32_t access)
{
    uint64_t reported_address;
    uint32_t reported_access;
    return aarch64_user_fault_request(frame, &reported_address, &reported_access) &&
        reported_address == address && reported_access == access;
}

static int check_faults(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                        struct aarch64_fpsimd_state *fpsimd, uint64_t entry)
{
    enum { INSTRUCTION_ABORT = 0x20, DATA_ABORT = 0x24, SVC64 = 0x15 };
    enum { PERMISSION_LEVEL3 = 0xf, TRANSLATION_LEVEL3 = 7, WRITE = 1U << 6 };
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (frame->esr >> 26 != DATA_ABORT || (frame->esr & 0x7f) != (WRITE | PERMISSION_LEVEL3) ||
        frame->far != entry) return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    uint64_t address;
    uint32_t access;
    if (frame->esr >> 26 != DATA_ABORT || (frame->esr & 0x7f) != PERMISSION_LEVEL3 ||
        frame->far != (uintptr_t)__kernel_start || aarch64_user_fault_request(frame, &address, &access))
        return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (frame->esr >> 26 != DATA_ABORT || (frame->esr & 0x7f) != TRANSLATION_LEVEL3 ||
        frame->far != stack_top - BOAROS_PAGE_SIZE - 8) return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (frame->esr >> 26 != INSTRUCTION_ABORT || (frame->esr & 0x3f) != PERMISSION_LEVEL3 ||
        !page_fault(frame, frame->x[19], ARCH_MMU_EXECUTE)) return 0;
    frame->pc = frame->x[4];
    aarch64_user_resume(frame, test_context(space), fpsimd);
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

static uint32_t uniform_protection(void *context, uint64_t address)
{
    (void)address;
    return *(const uint32_t *)context;
}

static int check_live_leaf(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                           struct aarch64_fpsimd_state *fpsimd)
{
    const uint32_t read_write = ARCH_MMU_READ | ARCH_MMU_WRITE;
    uint64_t address = frame->x[9];
    struct kernel_mm_leaf first, current;
    struct arch_mmu_mapping mapping;
    if (arch_mmu_user_space_destroy(space) != ARCH_MMU_STATUS_STATE ||
        arch_mmu_user_leaf_snapshot(space, address + 7, &first) ||
        first.virtual_address != address || first.permissions != (read_write | ARCH_MMU_USER) ||
        arch_mmu_user_lookup(space, address + 7, &mapping) ||
        mapping.physical_address != first.physical_address + 7 || mapping.permissions != first.permissions)
        return 0;

    /* Keep this root installed from the warm read through all updates. */
    aarch64_user_resume(frame, test_context(space), fpsimd);
    uint64_t start = address - BOAROS_PAGE_SIZE, end = address + 2 * BOAROS_PAGE_SIZE;
    uint64_t at = start, physical;
    uint32_t read_only = ARCH_MMU_READ;
    if (!is_syscall(frame, 0x31) ||
        arch_mmu_user_protect_batch(space, &at, start, end, uniform_protection, &read_only) ||
        at != end ||
        arch_mmu_user_protect_batch(space, &at, start, end, uniform_protection, &read_only) !=
            ARCH_MMU_STATUS_NOT_MAPPED ||
        !arch_mmu_user_base_page(space, address + 7, ARCH_MMU_READ, &physical) ||
        physical != first.physical_address || arch_mmu_user_base_page(space, address, ARCH_MMU_WRITE, &physical))
        return 0;
    aarch64_user_sync_translations(space, start, end - start);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, address, 0x40 | 0x0f) || !page_fault(frame, address, ARCH_MMU_WRITE))
        return 0;
    frame->pc += 4;

    if (arch_mmu_user_protect_resident_page(space, address, 0) ||
        arch_mmu_user_lookup(space, address, &mapping) != ARCH_MMU_STATUS_NOT_MAPPED ||
        arch_mmu_user_leaf_snapshot(space, address, &current) ||
        current.permissions || current.physical_address != first.physical_address)
        return 0;
    arch_mmu_flush_space_address(space, address);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, address, 7) || arch_mmu_user_protect_resident_page(space, address, read_write))
        return 0;
    arch_mmu_flush_space_address(space, address);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x32)) return 0;

    uint64_t pages = physical_page_available(space->allocator);
    struct kernel_mm_detach_cursor cursor = {0};
    struct kernel_mm_retirement retired = {0};
    if (arch_mmu_user_detach_range(space, address, address + BOAROS_PAGE_SIZE,
            &cursor, &retired, NULL, NULL) != ARCH_MMU_STATUS_NOT_MAPPED ||
        arch_mmu_user_leaf_snapshot(space, address, &current) != ARCH_MMU_STATUS_NOT_MAPPED ||
        retired.count != 3 || !retired.nonleaf || retired.pages[0] != first.physical_address ||
        physical_page_available(space->allocator) != pages) return 0;
    aarch64_user_sync_translations(space, 0, UINT64_MAX);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, address, 5)) return 0;
    kernel_mm_retirement_release(space->allocator, &retired);
    if (physical_page_available(space->allocator) != pages + 3 ||
        arch_mmu_user_map_zeroed_page(space, address, read_write) ||
        arch_mmu_user_map_zeroed_page(space, address, read_write) != ARCH_MMU_STATUS_CONFLICT ||
        physical_page_available(space->allocator) != pages) return 0;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    return is_syscall(frame, 0x33);
}

static int allocate_table_candidates(struct physical_page_allocator *allocator,
                                     struct kernel_mm_leaf_preparation *prepared, unsigned mask)
{
    for (unsigned i = 0; i < 2; ++i) {
        if (!(mask & (1U << i))) continue;
        if (physical_page_allocate(allocator, &prepared->tables[i])) return 0;
        memset(aarch64_direct_pointer(prepared->tables[i]), 0, BOAROS_PAGE_SIZE);
    }
    return 1;
}

static int fork_policy(void *context, uint64_t address)
{
    uint64_t private = *(const uint64_t *)context;
    if (address == private) return ARCH_MMU_FORK_PRIVATE;
    if (address == private + BOAROS_PAGE_SIZE) return ARCH_MMU_FORK_SKIP;
    return ARCH_MMU_FORK_SHARED;
}

static enum arch_mmu_status fail_child_copy(void *context, uint64_t address, uint64_t physical,
                                          uint64_t cookie)
{
    (void)physical;
    (void)cookie;
    return address == *(const uint64_t *)context ? ARCH_MMU_STATUS_NO_MEMORY : ARCH_MMU_STATUS_STATE;
}

static int check_mapping_window(struct arch_mmu_user_space *space, uint64_t address,
                                uint64_t first, uint64_t second)
{
    unsigned empty;
    if (arch_mmu_user_empty_window(space, address, 5, &empty) || empty != 0x1c ||
        arch_mmu_user_empty_window(space, AARCH64_USER_TOP - BOAROS_PAGE_SIZE, 2, &empty) !=
            ARCH_MMU_STATUS_INVALID)
        return 0;
    uint64_t refs[3];
    for (unsigned i = 0; i < 3; ++i)
        if (physical_page_allocate(space->allocator, &refs[i])) return 0;
    memset(aarch64_direct_pointer(refs[1]), 0, BOAROS_PAGE_SIZE);
    memset(aarch64_direct_pointer(refs[2]), 0, BOAROS_PAGE_SIZE);
    *(uint64_t *)aarch64_direct_pointer(refs[1]) = first;
    *(uint64_t *)aarch64_direct_pointer(refs[2]) = second;
    if (arch_mmu_user_map_required_window(space, address, 0x16, refs, ARCH_MMU_READ, 0, 1) ||
        arch_mmu_user_empty_window(space, address, 5, &empty) || empty != 0x1c ||
        arch_mmu_user_map_required_window(space, address, 0x16, refs, ARCH_MMU_READ, 0, 4) != 0x14 ||
        physical_page_release(space->allocator, refs[0]) ||
        arch_mmu_user_empty_window(space, address, 5, &empty) || empty != 0x08)
        return 0;
    aarch64_user_sync_translations(space, address, 5 * BOAROS_PAGE_SIZE);
    return 1;
}

static int check_live_move(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                           struct aarch64_fpsimd_state *fpsimd, uint64_t physical)
{
    uint64_t source = frame->x[10], destination = source + (UINT64_C(1) << 31);
    struct kernel_mm_leaf_preparation prepared = KERNEL_MM_LEAF_PREPARATION_INIT;
    struct kernel_mm_leaf leaf;
    unsigned missing;
    uint32_t resident = space->leaf_pages;
    if (arch_mmu_user_leaf_missing_order(space, destination, 0, &missing) || missing != 3 ||
        !allocate_table_candidates(space->allocator, &prepared, missing) ||
        arch_mmu_user_prepare_move(space, destination, 0, &prepared) ||
        prepared.tables[0] != KERNEL_MM_NO_PAGE || prepared.tables[1] != KERNEL_MM_NO_PAGE ||
        arch_mmu_user_leaf_snapshot(space, destination, &leaf) != ARCH_MMU_STATUS_NOT_MAPPED ||
        arch_mmu_user_move_leaf(space, source, source + 2 * BOAROS_PAGE_SIZE, 0) != ARCH_MMU_STATUS_CONFLICT ||
        arch_mmu_user_move_leaf(space, source, destination, 0) ||
        arch_mmu_user_leaf_snapshot(space, destination, &leaf) || leaf.physical_address != physical ||
        space->leaf_pages != resident)
        return 0;

    frame->x[13] = destination;
    aarch64_user_sync_translations(space, 0, UINT64_MAX);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, source, 7)) return 0;
    frame->pc += 4;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x38)) return 0;

    struct kernel_mm_detach_cursor detach = {0};
    struct kernel_mm_retirement retired = {0};
    if (arch_mmu_user_detach_range(space, destination, destination + BOAROS_PAGE_SIZE,
            &detach, &retired, NULL, NULL) != ARCH_MMU_STATUS_NOT_MAPPED || retired.count != 3)
        return 0;
    aarch64_user_sync_translations(space, 0, UINT64_MAX);
    kernel_mm_retirement_release(space->allocator, &retired);
    return 1;
}

static int check_copy_on_write(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                               struct aarch64_fpsimd_state *fpsimd)
{
    uint64_t address = UINT64_C(1) << 37;
    const uint64_t original_value = 0xa46a;
    const uint32_t read_write = ARCH_MMU_READ | ARCH_MMU_WRITE;
    struct physical_page_allocator *allocator = space->allocator;
    struct arch_mmu_user_space failed = {0}, clone = {0}, peer = {0};
    struct kernel_raw_rwlock metadata;
    struct kernel_mm_leaf_preparation prepared = KERNEL_MM_LEAF_PREPARATION_INIT;
    struct kernel_mm_leaf leaf;
    struct kernel_mm_retirement retired = {0};
    uint64_t original, replacement, peer_root, cursor, visited, cookie;
    uint64_t *cow_slot;
    unsigned missing;
    int changed = 0;

    uint64_t pages = physical_page_available(allocator);
    frame->x[10] = address;
    frame->x[11] = original_value;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, address, 5) || !page_fault(frame, address, ARCH_MMU_READ) ||
        arch_mmu_user_empty_window(space, address, 32, &missing) || missing != UINT32_MAX ||
        arch_mmu_user_leaf_missing(space, address, &missing) || missing != 3 ||
        physical_page_allocate(allocator, &original)) return 0;
    memset(aarch64_direct_pointer(original), 0, BOAROS_PAGE_SIZE);
    *(uint64_t *)aarch64_direct_pointer(original) = original_value;

    /* A missing leaf table must not consume the prepared middle table. */
    if (!allocate_table_candidates(allocator, &prepared, 1)) return 0;
    uint64_t middle = prepared.tables[0];
    uint64_t prepared_pages = physical_page_available(allocator);
    uint32_t before_tables = space->table_pages;
    if (arch_mmu_user_map_prepared_page(space, address, original, read_write, 0,
            &prepared) != ARCH_MMU_STATUS_NEED_TABLES ||
        prepared.table_mask != 3 || prepared.tables[0] != middle ||
        physical_page_available(allocator) != prepared_pages || space->table_pages != before_tables ||
        arch_mmu_user_leaf_probe(space, address, &leaf, &missing) != ARCH_MMU_STATUS_NOT_MAPPED ||
        missing != 3 || !allocate_table_candidates(allocator, &prepared, 2) ||
        arch_mmu_user_map_prepared_page(space, address, original, read_write, 0, &prepared) ||
        prepared.table_mask != 3 || space->table_pages != before_tables + 2 ||
        prepared.tables[0] != KERNEL_MM_NO_PAGE || prepared.tables[1] != KERNEL_MM_NO_PAGE)
        return 0;

    aarch64_user_sync_translations(space, address, BOAROS_PAGE_SIZE);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x34) ||
        arch_mmu_user_map_zeroed_page(space, address + BOAROS_PAGE_SIZE, 0) ||
        !check_mapping_window(space, address, original_value, frame->x[6])) return 0;

    uint64_t before_fork = physical_page_available(allocator);
    if (arch_mmu_user_space_fork_prepare(&failed, space, fork_policy, fail_child_copy, &address) !=
            ARCH_MMU_STATUS_NO_MEMORY || arch_mmu_user_space_destroy(&failed) ||
        physical_page_available(allocator) != before_fork ||
        arch_mmu_user_space_fork_prepare(&clone, space, fork_policy, NULL, &address) ||
        arch_mmu_user_leaf_snapshot(space, address, &leaf) || leaf.cow ||
        leaf.permissions != (read_write | ARCH_MMU_USER)) return 0;

    uint32_t cloned_tables = clone.table_pages;
    if (cloned_tables < 3 || before_fork - physical_page_available(allocator) != cloned_tables) return 0;
    int cow;
    uint64_t shared;
    cursor = address;
    if (arch_mmu_user_next_owned(&clone, &cursor, address + 2 * BOAROS_PAGE_SIZE, &visited) ||
        visited != address ||
        arch_mmu_user_next_owned(&clone, &cursor, address + 2 * BOAROS_PAGE_SIZE, &visited) !=
            ARCH_MMU_STATUS_NOT_MAPPED ||
        arch_mmu_user_owned_snapshot(&clone, address, &shared, &cow) || shared != original || !cow ||
        arch_mmu_user_leaf_snapshot(&clone, frame->x[9], &leaf) || leaf.cow ||
        leaf.permissions != (read_write | ARCH_MMU_USER) ||
        arch_mmu_user_space_move(&peer, &clone) || clone.table_pages || peer.table_pages != cloned_tables ||
        arch_mmu_user_space_context(&clone, &peer_root) != ARCH_MMU_STATUS_STATE ||
        arch_mmu_user_space_context(&peer, &peer_root)) return 0;

    kernel_raw_rwlock_init(&metadata, KERNEL_RAW_RANK_MM);
    if (arch_mmu_user_space_fork_commit(space, &peer, &metadata, fork_policy, &address, &changed) ||
        !changed || arch_mmu_user_cow_snapshot(space, address, &cookie, &shared) || shared != original ||
        arch_mmu_user_leaf_probe_slot(space, address, &leaf, NULL, &cow_slot) ||
        !leaf.cow || leaf.cookie != cookie || leaf.permissions != (ARCH_MMU_READ | ARCH_MMU_USER)) return 0;
    aarch64_user_sync_translations(space, 0, UINT64_MAX);
    struct aarch64_user_frame child_frame = *frame;
    child_frame.x[12] = 1;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, address, 0x40 | 0x0f) || !page_fault(frame, address, ARCH_MMU_WRITE) ||
        arch_mmu_user_cow_commit(space, address, leaf.cookie, KERNEL_MM_NO_PAGE,
            read_write, &retired) != ARCH_MMU_STATUS_CONFLICT ||
        physical_page_allocate(allocator, &replacement)) return 0;
    memcpy(aarch64_direct_pointer(replacement), aarch64_direct_pointer(original), BOAROS_PAGE_SIZE);
    if (arch_mmu_user_cow_replace_prepared_at(space, address, cow_slot, cookie ^ 8U, replacement,
            read_write, &retired) != ARCH_MMU_STATUS_CONFLICT || retired.count ||
        arch_mmu_user_cow_replace_prepared_at(space, address, cow_slot, cookie, replacement,
            read_write, &retired) ||
        retired.count != 1 || retired.pages[0] != original) return 0;
    kernel_mm_retirement_release(allocator, &retired);

    /* The retry writes the private copy, while the peer keeps the original. */
    aarch64_user_resume(frame, test_context(space), fpsimd);
    struct aarch64_fpsimd_state child_fpsimd = {0};
    aarch64_user_resume(&child_frame, peer_root, &child_fpsimd);
    int resumed = is_syscall(frame, 0x35) && is_syscall(&child_frame, 0x36);
    if (resumed &&
        !arch_mmu_user_leaf_probe_slot(&peer, address, &leaf, NULL, &cow_slot) &&
        leaf.physical_address == original && physical_page_cow_borrow(allocator, original) == 1 &&
        !arch_mmu_user_cow_upgrade(&peer, cow_slot, leaf.cookie, read_write)) {
        aarch64_user_sync_translations(&peer, address, BOAROS_PAGE_SIZE);
        aarch64_user_resume(&child_frame, peer_root, &child_fpsimd);
        resumed = is_syscall(&child_frame, 0x37);
    } else resumed = 0;
    aarch64_user_forget_fpsimd(&child_fpsimd);
    if (!resumed || *(uint64_t *)aarch64_direct_pointer(original) != 0 ||
        *(uint64_t *)aarch64_direct_pointer(replacement) != frame->x[6] ||
        retired.count || arch_mmu_user_space_destroy(&peer) ||
        !check_live_move(space, frame, fpsimd, replacement)) return 0;

    struct kernel_mm_detach_cursor detach = {0};
    if (arch_mmu_user_detach_range(space, address, address + 5 * BOAROS_PAGE_SIZE,
            &detach, &retired, NULL, NULL) != ARCH_MMU_STATUS_NOT_MAPPED || retired.count != 5) return 0;
    aarch64_user_sync_translations(space, 0, UINT64_MAX);
    kernel_mm_retirement_release(allocator, &retired);
    return physical_page_available(allocator) == pages;
}

struct retirement_check {
    struct arch_mmu_user_space *space;
    uint64_t last;
    unsigned leaves;
    int bad;
};

static void check_before_detach(void *owner, uint64_t address, uint64_t physical)
{
    struct retirement_check *check = owner;
    struct kernel_mm_leaf leaf;
    if ((check->leaves && address <= check->last) ||
        arch_mmu_user_leaf_snapshot(check->space, address, &leaf) || leaf.physical_address != physical)
        check->bad = 1;
    check->last = address;
    ++check->leaves;
}

static int check_retirement_batches(struct arch_mmu_user_space *space, uint64_t start,
                                    uint64_t end, int file_only, unsigned expected_leaves)
{
    struct kernel_mm_detach_cursor cursor = {.file_only = file_only};
    struct retirement_check check = {.space = space};
    unsigned posted = 0;
    for (unsigned i = 0; i < 64; ++i) {
        struct kernel_mm_retirement retired = {0};
        uint64_t available = physical_page_available(space->allocator);
        enum arch_mmu_status status = arch_mmu_user_detach_range(space, start, end,
            &cursor, &retired, check_before_detach, &check);
        if (check.bad || physical_page_available(space->allocator) != available) return 0;
        if (retired.count) {
            aarch64_user_sync_translations(space, 0, UINT64_MAX);
            available += retired.count;
            kernel_mm_retirement_release(space->allocator, &retired);
            if (physical_page_available(space->allocator) != available) return 0;
            ++posted;
        }
        if (status == ARCH_MMU_STATUS_NOT_MAPPED)
            return check.leaves == expected_leaves && (file_only || posted > 1);
        if (status != ARCH_MMU_STATUS_OK) return 0;
    }
    return 0;
}

static int check_sparse_retirement(struct physical_page_allocator *allocator)
{
    const uint32_t read_write = ARCH_MMU_READ | ARCH_MMU_WRITE;
    const uint64_t boundary = UINT64_C(1) << 30;
    const uint64_t start = boundary - 20 * BOAROS_PAGE_SIZE;
    const uint64_t neighbor = start - BOAROS_PAGE_SIZE;
    const uint64_t end = 2 * boundary + BOAROS_PAGE_SIZE;
    uint64_t pages = physical_page_available(allocator);
    struct arch_mmu_user_space space = {0};
    if (!aarch64_user_space_create(allocator, &space)) return 0;
    int passed = 0;
    for (uint64_t at = neighbor; at <= boundary; at += BOAROS_PAGE_SIZE)
        if (arch_mmu_user_map_zeroed_page(&space, at, read_write)) goto out;
    if (arch_mmu_user_map_zeroed_page(&space, 2 * boundary, 0)) goto out;

    uint64_t file_address = boundary + BOAROS_PAGE_SIZE;
    uint64_t file_page;
    if (physical_page_allocate(allocator, &file_page)) goto out;
    struct kernel_mm_leaf_preparation prepared = KERNEL_MM_LEAF_PREPARATION_INIT;
    if (arch_mmu_user_map_prepared_page(&space, file_address, file_page, read_write,
            KERNEL_MM_LEAF_COW | KERNEL_MM_LEAF_FILE, &prepared)) {
        if (physical_page_release(allocator, file_page)) __builtin_trap();
        goto out;
    }

    uint32_t no_access = 0;
    uint64_t cursor = start;
    if (space.table_pages != 7 || space.leaf_pages != 23 || space.protected_pages != 1 || space.peak_resident_pages != 24 ||
        arch_mmu_user_protect_batch(&space, &cursor, start, end, uniform_protection, &no_access) ||
        cursor != start + 16 * BOAROS_PAGE_SIZE || space.leaf_pages != 7 || space.protected_pages != 17 ||
        arch_mmu_user_protect_batch(&space, &cursor, start, end, uniform_protection, &no_access) ||
        cursor != boundary || space.leaf_pages != 3 || space.protected_pages != 21 ||
        arch_mmu_user_protect_batch(&space, &cursor, start, end, uniform_protection, &no_access) ||
        cursor != boundary + 16 * BOAROS_PAGE_SIZE || space.leaf_pages != 1 || space.protected_pages != 23 ||
        arch_mmu_user_protect_batch(&space, &cursor, start, end, uniform_protection, &no_access) ||
        cursor != end || space.protected_pages != 23 || space.protect_visits != 37 ||
        arch_mmu_user_protect_batch(&space, &cursor, start, end, uniform_protection, &no_access) !=
            ARCH_MMU_STATUS_NOT_MAPPED)
        goto out;
    struct kernel_mm_leaf retained;
    passed = check_retirement_batches(&space, start, end, 1, 1) &&
        arch_mmu_user_leaf_snapshot(&space, file_address, &retained) == ARCH_MMU_STATUS_NOT_MAPPED &&
        check_retirement_batches(&space, start, end, 0, 22) &&
        arch_mmu_user_leaf_snapshot(&space, neighbor, &retained) == ARCH_MMU_STATUS_OK &&
        retained.permissions == (read_write | ARCH_MMU_USER) &&
        arch_mmu_user_leaf_snapshot(&space, 2 * boundary, &retained) == ARCH_MMU_STATUS_NOT_MAPPED &&
        space.table_pages == 3 && space.leaf_pages == 1 && !space.protected_pages && space.peak_resident_pages == 24;
out:
    return !arch_mmu_user_space_destroy(&space) && passed && physical_page_available(allocator) == pages;
}

static int check_block_split(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
    struct aarch64_fpsimd_state *fpsimd, uint64_t base, uint64_t physical)
{
    struct physical_page_allocator *allocator = space->allocator;
    uint64_t end = base + ARCH_MMU_HUGE_SIZE, cursor = base, table;
    uint32_t no_access = 0, block_pages = 1U << ARCH_MMU_HUGE_ORDER;
    uint32_t resident = space->leaf_pages, protected = space->protected_pages;
    struct kernel_mm_leaf original, leaf;
    if (arch_mmu_user_leaf_snapshot(space, frame->x[14], &original) ||
        original.physical_address != physical || original.order != ARCH_MMU_HUGE_ORDER ||
        arch_mmu_user_protect_batch(space, &cursor, base, end, uniform_protection, &no_access) ||
        cursor != end || space->leaf_pages != resident - block_pages ||
        space->protected_pages != protected + block_pages ||
        arch_mmu_user_leaf_snapshot(space, frame->x[14], &leaf) ||
        leaf.permissions || leaf.physical_address != physical ||
        physical_page_allocate(allocator, &table))
        return 0;
    aarch64_user_sync_translations(space, base, ARCH_MMU_HUGE_SIZE);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, frame->x[14], 6) || !page_fault(frame, frame->x[14], ARCH_MMU_READ))
        return 0;

    uint64_t *entries = aarch64_direct_pointer(table);
    for (unsigned i = 0; i < block_pages; ++i)
        entries[i] = arch_mmu_user_thp_base_entry(physical + (uint64_t)i * BOAROS_PAGE_SIZE, &original);
    physical_page_mark_thp(allocator, physical);
    physical_page_split_thp(allocator, physical, original.order);
    uint32_t tables = space->table_pages;
    arch_mmu_user_thp_install_split(space, &original, table);
    if (space->table_pages != tables + 1) return 0;
    aarch64_user_sync_translations(space, base, ARCH_MMU_HUGE_SIZE);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x3b) || space->leaf_pages != resident || space->protected_pages != protected ||
        arch_mmu_user_leaf_snapshot(space, frame->x[14], &leaf) || leaf.order ||
        leaf.physical_address != physical + 3 * BOAROS_PAGE_SIZE ||
        *(uint64_t *)aarch64_direct_pointer(physical + frame->x[15] - base))
        return 0;
    struct kernel_mm_detach_cursor detach = {0};
    struct kernel_mm_retirement retired = {0};
    uint64_t address = frame->x[14] & ~BOAROS_PAGE_MASK;
    if (arch_mmu_user_detach_range(space, address, address + BOAROS_PAGE_SIZE, &detach,
            &retired, NULL, NULL) != ARCH_MMU_STATUS_NOT_MAPPED ||
        retired.count != 1 || retired.nonleaf || retired.compound)
        return 0;
    aarch64_user_sync_translations(space, address, BOAROS_PAGE_SIZE);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, frame->x[14], 7)) return 0;
    frame->pc += 4;
    kernel_mm_retirement_release(allocator, &retired);
    return check_retirement_batches(space, base, end, 0, block_pages - 1);
}

static int check_user_block(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                            struct aarch64_fpsimd_state *fpsimd)
{
    uint64_t base = UINT64_C(1) << 38, end = base + ARCH_MMU_HUGE_SIZE;
    const uint32_t read_write = ARCH_MMU_READ | ARCH_MMU_WRITE, order = ARCH_MMU_HUGE_ORDER;
    struct physical_page_allocator *allocator = space->allocator;
    uint64_t available = physical_page_available(allocator);
    uint64_t original, replacement, offset = 3 * BOAROS_PAGE_SIZE + 8;
    uint64_t last = ARCH_MMU_HUGE_SIZE - BOAROS_PAGE_SIZE + 8;
    struct kernel_mm_leaf_preparation prepared = KERNEL_MM_LEAF_PREPARATION_INIT;
    struct kernel_mm_leaf leaf;
    struct arch_mmu_mapping mapping;
    unsigned missing, empty;
    if (arch_mmu_user_leaf_missing_order(space, base, order, &missing) || missing != 1 ||
        physical_page_allocate_order_nosleep(allocator, order, &original))
        return 0;
    void *bytes = aarch64_direct_pointer(original);
    memset(bytes, 0, ARCH_MMU_HUGE_SIZE);
    *(uint64_t *)((char *)bytes + offset) = frame->x[6];
    *(uint64_t *)((char *)bytes + last) = frame->x[6];
    if (arch_mmu_user_map_prepared_order(space, base, original, read_write, 0, order, &prepared) !=
            ARCH_MMU_STATUS_NEED_TABLES || prepared.table_mask != 1 ||
        !allocate_table_candidates(allocator, &prepared, 1) ||
        arch_mmu_user_map_prepared_order(space, base, original, read_write, 0, order, &prepared) ||
        prepared.tables[0] != KERNEL_MM_NO_PAGE ||
        arch_mmu_user_empty_window(space, base + BOAROS_PAGE_SIZE, 32, &empty) || empty ||
        arch_mmu_user_lookup(space, base + offset, &mapping) || mapping.physical_address != original + offset ||
        arch_mmu_user_leaf_missing(space, base + BOAROS_PAGE_SIZE, &missing) != ARCH_MMU_STATUS_CONFLICT)
        return 0;
    struct kernel_mm_detach_cursor detach = {0};
    struct kernel_mm_retirement retired = {0};
    if (arch_mmu_user_detach_range(space, base, base + BOAROS_PAGE_SIZE, &detach,
            &retired, NULL, NULL) != ARCH_MMU_STATUS_INVALID || retired.count)
        return 0;

    frame->x[14] = base + offset;
    frame->x[15] = base + last;
    aarch64_user_sync_translations(space, base, ARCH_MMU_HUGE_SIZE);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    struct arch_mmu_user_space peer = {0};
    struct kernel_raw_rwlock metadata;
    kernel_raw_rwlock_init(&metadata, KERNEL_RAW_RANK_MM);
    int changed = 0;
    if (!is_syscall(frame, 0x39) ||
        arch_mmu_user_space_fork_prepare(&peer, space, fork_policy, NULL, &base) ||
        arch_mmu_user_space_fork_commit(space, &peer, &metadata, fork_policy, &base, &changed) || !changed ||
        arch_mmu_user_leaf_snapshot(space, frame->x[14], &leaf) || !leaf.cow || leaf.order != order)
        return 0;
    aarch64_user_sync_translations(space, base, ARCH_MMU_HUGE_SIZE);
    struct aarch64_user_frame child = *frame;
    child.x[12] = 1;
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!data_abort(frame, frame->x[14], 0x40 | 0x0e) ||
        arch_mmu_user_cow_commit_order(space, base, leaf.cookie, KERNEL_MM_NO_PAGE,
            read_write, order, &retired) != ARCH_MMU_STATUS_CONFLICT ||
        physical_page_allocate_order_nosleep(allocator, order, &replacement))
        return 0;
    memcpy(aarch64_direct_pointer(replacement), bytes, ARCH_MMU_HUGE_SIZE);
    if (arch_mmu_user_cow_commit_order(space, base, leaf.cookie, replacement, read_write, order, &retired) ||
        retired.count != 1 || !retired.compound || retired.orders[0] != order || retired.pages[0] != original)
        return 0;
    kernel_mm_retirement_release(allocator, &retired);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    struct aarch64_fpsimd_state child_fpsimd = {0};
    aarch64_user_resume(&child, test_context(&peer), &child_fpsimd);
    aarch64_user_forget_fpsimd(&child_fpsimd);
    if (!is_syscall(frame, 0x3a) || !is_syscall(&child, 0x3c)) return 0;

    /* The surviving peer returns its compound owner and empty middle table. */
    if (arch_mmu_user_detach_range(&peer, base, end, &detach, &retired, NULL, NULL) !=
            ARCH_MMU_STATUS_NOT_MAPPED || retired.count != 2 || !retired.compound || !retired.nonleaf ||
        retired.pages[0] != original || retired.orders[0] != order) return 0;
    aarch64_user_sync_translations(&peer, 0, UINT64_MAX);
    kernel_mm_retirement_release(allocator, &retired);
    return !arch_mmu_user_space_destroy(&peer) && check_block_split(space, frame, fpsimd, base, replacement) &&
        physical_page_available(allocator) == available;
}

static int check_written_code(struct arch_mmu_user_space *space, struct aarch64_user_frame *frame,
                               struct aarch64_fpsimd_state *fpsimd)
{
    const uint64_t address = UINT64_C(3) << 36;
    const uint32_t rwx = ARCH_MMU_READ | ARCH_MMU_WRITE | ARCH_MMU_EXECUTE;
    uint64_t before = physical_page_available(space->allocator);
    uint32_t *code = map_zeroed_page(space, address, ARCH_MMU_READ | ARCH_MMU_WRITE);
    if (!code) return 0;
    code[0] = 0x52800000U | (11U << 5); /* mov w0, #11 */
    code[1] = 0xd65f03c0U;            /* ret */
    if (arch_mmu_user_protect_resident_page(space, address, ARCH_MMU_EXECUTE)) return 0;
    frame->x[16] = address;
    struct arch_mmu_mapping mapping;
    if (arch_mmu_user_lookup(space, address, &mapping) ||
        mapping.permissions != (ARCH_MMU_READ | ARCH_MMU_EXECUTE | ARCH_MMU_USER))
        return 0;
    arch_mmu_sync_user_space(space, 0, address, BOAROS_PAGE_SIZE, 1);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x3d) || arch_mmu_user_protect_resident_page(space, address, rwx)) return 0;

    uint32_t replacement = 0x52800000U | (22U << 5); /* mov w0, #22 */
    code[0] = replacement;
    frame->x[17] = replacement;
    arch_mmu_clean_user_code_alias(code, sizeof(code[0]));
    arch_mmu_sync_user_space(space, 1, address, BOAROS_PAGE_SIZE, 1);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x3e) || code[0] != replacement || frame->x[0] != 22) return 0;

    uint64_t page;
    if (physical_page_allocate(space->allocator, &page)) return 0;
    uint32_t *later = aarch64_direct_pointer(page);
    memset(later, 0, BOAROS_PAGE_SIZE);
    later[0] = 0x52800000U | (33U << 5); /* mov w0, #33 */
    later[1] = code[1];
    if (arch_mmu_user_map_required_window(space, address, 2, &page, ARCH_MMU_EXECUTE, 0, 1) != 2)
        return 0;
    frame->x[18] = address + BOAROS_PAGE_SIZE;
    arch_mmu_sync_user_space(space, 0, address, 2 * BOAROS_PAGE_SIZE, 1);
    aarch64_user_resume(frame, test_context(space), fpsimd);
    if (!is_syscall(frame, 0x3f) || frame->x[0] != 33) return 0;

    struct kernel_mm_detach_cursor detach = {0};
    struct kernel_mm_retirement retired = {0};
    if (arch_mmu_user_detach_range(space, address, address + 2 * BOAROS_PAGE_SIZE, &detach,
            &retired, NULL, NULL) != ARCH_MMU_STATUS_NOT_MAPPED || retired.count != 4)
        return 0;
    arch_mmu_flush_space_all(space);
    kernel_mm_retirement_release(space->allocator, &retired);
    return physical_page_available(space->allocator) == before;
}

struct user_test {
    struct arch_mmu_user_space space;
    struct aarch64_user_frame frame;
    struct aarch64_fpsimd_state fpsimd;
    struct arch_switch_context worker;
    struct arch_switch_context *boot;
    uint64_t stack, stack_alias, entry;
    int exchanged, passed;
};

static void run_on_kernel_stack(void *arg)
{
    struct user_test *test = arg;
    uintptr_t sp = arch_current_stack();
    uintptr_t stack = test->stack_alias;
    volatile uint64_t cookie = test->stack;
    if (arch_current_thread_get() == test && sp >= stack && sp < stack + KERNEL_STACK_BYTES)
        test->exchanged = exchange(&test->space, &test->frame, &test->fpsimd);
    arch_context_switch(&test->worker, test->boot);
    test->passed = test->exchanged && cookie == test->stack && arch_current_thread_get() == test &&
        check_faults(&test->space, &test->frame, &test->fpsimd, test->entry);
    if (test->passed) {
        uint64_t previous = arch_mmu_current_context();
        if (arch_mmu_switch_context(test_context(&test->space))) __builtin_trap();
        test->passed = check_live_leaf(&test->space, &test->frame, &test->fpsimd) &&
            check_copy_on_write(&test->space, &test->frame, &test->fpsimd) &&
            check_user_block(&test->space, &test->frame, &test->fpsimd) &&
            check_written_code(&test->space, &test->frame, &test->fpsimd);
        if (arch_mmu_switch_context(previous)) __builtin_trap();
    }
    arch_context_switch(&test->worker, test->boot);
    __builtin_trap();
}

static uint64_t kernel_read_translation(uint64_t address)
{
    uint64_t result;
    __asm__ volatile("at s1e1r, %1\n\tisb\n\tmrs %0, par_el1"
                     : "=r"(result) : "r"(address) : "memory");
    return result;
}

static int prepare_tagged_load(struct arch_mmu_user_space *space, uint64_t address, uint32_t value)
{
    uint32_t *code = map_zeroed_page(space, address, ARCH_MMU_READ | ARCH_MMU_WRITE);
    if (!code) return 0;
    code[0] = 0xb9400020; /* ldr w0, [x1] */
    code[1] = 0xd4000001; /* svc #0 */
    code[2] = value;
    return !arch_mmu_user_protect_resident_page(space, address, ARCH_MMU_READ | ARCH_MMU_EXECUTE);
}

static int run_tagged_load(struct arch_mmu_user_space *space, uint64_t address, uint32_t expected,
    struct aarch64_fpsimd_state *fpsimd)
{
    struct aarch64_user_frame frame = { .pc = address, .sp = stack_top };
    frame.x[1] = address + 2 * sizeof(uint32_t);
    aarch64_user_resume(&frame, test_context(space), fpsimd);
    return is_syscall(&frame, 0) && frame.x[0] == expected;
}

static int check_asid_reuse(struct physical_page_allocator *allocator)
{
    static struct arch_mmu_user_space spaces[257];
    const uint64_t address = UINT64_C(0x20000);
    const uint64_t available = physical_page_available(allocator);
    uint64_t tcr;
    __asm__ volatile("mrs %0, tcr_el1" : "=r"(tcr));
    int wide = (tcr & (UINT64_C(1) << 36)) != 0;
    for (unsigned i = 0; i < sizeof(spaces) / sizeof(spaces[0]); ++i) {
        unsigned expected = (wide || i < 254) ? i + 2 : AARCH64_SHARED_ASID;
        if (!aarch64_user_space_create(allocator, &spaces[i]) ||
            (test_context(&spaces[i]) >> AARCH64_ASID_SHIFT) != expected) return 0;
    }

    /* The narrow mode also exercises two live roots sharing tag 1. */
    struct arch_mmu_user_space *first = &spaces[wide ? 254 : 253], *other = &spaces[256];
    struct aarch64_fpsimd_state fpsimd = {0};
    struct kernel_mm_leaf old;
    uint16_t tag = first->asid;
    if (!prepare_tagged_load(first, address, 17) || !prepare_tagged_load(other, address, 23) ||
        arch_mmu_user_leaf_snapshot(first, address, &old) ||
        physical_page_acquire(allocator, old.physical_address) ||
        !run_tagged_load(first, address, 17, &fpsimd) ||
        !run_tagged_load(other, address, 23, &fpsimd) ||
        !run_tagged_load(first, address, 17, &fpsimd) ||
        arch_mmu_user_space_destroy(first)) return 0;

    if (!wide && (!prepare_tagged_load(&spaces[255], address, 29) ||
        !run_tagged_load(&spaces[255], address, 29, &fpsimd) ||
        !run_tagged_load(other, address, 23, &fpsimd))) return 0;

    struct arch_mmu_user_space replacement = {0};
    if (!aarch64_user_space_create(allocator, &replacement) || replacement.asid != tag ||
        !prepare_tagged_load(&replacement, address, 31) ||
        !run_tagged_load(&replacement, address, 31, &fpsimd) ||
        !run_tagged_load(other, address, 23, &fpsimd) ||
        arch_mmu_user_space_destroy(&replacement) ||
        physical_page_release(allocator, old.physical_address)) return 0;
    aarch64_user_forget_fpsimd(&fpsimd);
    for (unsigned i = 0; i < sizeof(spaces) / sizeof(spaces[0]); ++i)
        if (&spaces[i] != first && arch_mmu_user_space_destroy(&spaces[i])) return 0;
    if (physical_page_available(allocator) != available) return 0;
    aarch64_virt_puts(wide ? "AArch64 16-bit ASID separation and reuse passed\n" :
                           "AArch64 8-bit ASID separation, reuse and fallback passed\n");
    return 1;
}

static int check_tlbi_range(struct physical_page_allocator *allocator)
{
    const uint64_t code_address = 0x20000;
    const uint64_t start = (UINT64_C(1) << 38) + ARCH_MMU_HUGE_SIZE - BOAROS_PAGE_SIZE;
    const uint64_t end = start + 31 * BOAROS_PAGE_SIZE;
    const uint64_t points[] = {start - BOAROS_PAGE_SIZE, start, end - 2 * BOAROS_PAGE_SIZE,
                               end - BOAROS_PAGE_SIZE, end};
    struct arch_mmu_user_space space = {0};
    struct aarch64_fpsimd_state fpsimd = {0};
    uint64_t pages = physical_page_available(allocator);
    uint64_t previous = arch_mmu_current_context();
    if (!aarch64_user_space_create(allocator, &space)) return 0;
    uint32_t *code = map_zeroed_page(&space, code_address, ARCH_MMU_READ | ARCH_MMU_WRITE);
    if (!code) return 0;
    code[0] = 0xb9000020; /* str w0, [x1] */
    code[1] = 0xd4000001; /* svc #0 */
    if (arch_mmu_user_protect_resident_page(&space, code_address, ARCH_MMU_READ | ARCH_MMU_EXECUTE))
        return 0;
    arch_mmu_clean_user_code_alias(code, 2 * sizeof(*code));
    arch_mmu_sync_instructions();
    if (arch_mmu_switch_context(test_context(&space))) return 0;

    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); ++i) {
        if (!map_zeroed_page(&space, points[i], ARCH_MMU_READ | ARCH_MMU_WRITE)) return 0;
        struct aarch64_user_frame frame = { .pc = code_address, .sp = stack_top };
        frame.x[1] = points[i];
        aarch64_user_resume(&frame, test_context(&space), &fpsimd);
        if (!is_syscall(&frame, 0)) return 0;
    }

    for (unsigned i = 1; i < 4; ++i)
        if (arch_mmu_user_protect_resident_page(&space, points[i], ARCH_MMU_READ)) return 0;
    aarch64_user_sync_translations(&space, start, end - start);

    for (unsigned i = 0; i < sizeof(points) / sizeof(points[0]); ++i) {
        struct aarch64_user_frame frame = { .pc = code_address, .sp = stack_top };
        frame.x[1] = points[i];
        aarch64_user_resume(&frame, test_context(&space), &fpsimd);
        if (points[i] >= start && points[i] < end) {
            if (!data_abort(&frame, points[i], 0x40 | 0x0f)) return 0;
        } else if (!is_syscall(&frame, 0)) return 0;
    }
    aarch64_user_forget_fpsimd(&fpsimd);
    return !arch_mmu_switch_context(previous) && !arch_mmu_user_space_destroy(&space) &&
        physical_page_available(allocator) == pages;
}

static int check_native_user_copy(struct physical_page_allocator *allocator)
{
    const uint64_t address = 0x40000, end = address + BOAROS_PAGE_SIZE;
    const unsigned prefixes[] = {1, 7, 8, 16, 24, 25, 32, 40, 48, 56, 63, 64, 72};
    struct arch_mmu_user_space space = {0};
    uint64_t pages = physical_page_available(allocator);
    uint64_t previous = arch_mmu_current_context();
    if (!aarch64_user_space_create(allocator, &space)) return 0;
    unsigned char *page = map_zeroed_page(&space, address, ARCH_MMU_READ | ARCH_MMU_WRITE);
    if (!page || arch_mmu_switch_context(test_context(&space))) return 0;
    unsigned char *limit = page + BOAROS_PAGE_SIZE;
    enum { span = 80 };
    _Alignas(8) unsigned char storage[span + 8];
    unsigned char *buffer = storage + 1; /* Unaligned kernel operand. */

    for (unsigned i = 0; i < sizeof(prefixes) / sizeof(prefixes[0]); ++i) {
        unsigned prefix = prefixes[i];
        void *user = (void *)(uintptr_t)(end - prefix);
        memset(limit - span, 0x12, span);
        memset(buffer, 0x34, span);
        struct aarch64_uaccess_result result = aarch64_copy_from_user(buffer, user, span);
        if (!aarch64_uaccess_fault_retryable(result.cause) || result.remaining != span - prefix)
            return 0;
        for (unsigned j = 0; j < span; ++j)
            if (buffer[j] != (j < prefix ? 0x12 : 0x34)) return 0;

        memset(buffer, 0x56, span);
        result = aarch64_copy_to_user(user, buffer, span);
        if (!aarch64_uaccess_fault_retryable(result.cause) || result.remaining != span - prefix)
            return 0;
        for (unsigned j = 0; j < span; ++j)
            if ((limit - span)[j] != (j < span - prefix ? 0x12 : 0x56)) return 0;
    }
    for (unsigned n = 0; n < 8; ++n) {
        memset(limit - 8, 1, 8);
        (limit - 8)[n] = 0;
        memset(buffer, 0x34, span);
        struct aarch64_uaccess_result r = aarch64_copy_string_from_user(
            (char *)buffer, (const char *)(uintptr_t)(end - 8), span);
        if (r.cause || r.remaining != span - n || memcmp(buffer, limit - 8, n + 1) ||
            buffer[n + 1] != 0x34) return 0;
    }

    memset(limit - 24, 'x', 24);
    const char *string = (const char *)(uintptr_t)(end - 24);
    struct aarch64_uaccess_result result = aarch64_copy_string_from_user((char *)buffer, string, 40);
    if (!aarch64_uaccess_fault_retryable(result.cause) || result.remaining != 16 ||
        memcmp(buffer, limit - 24, 24)) return 0;
    limit[-1] = 0;
    result = aarch64_copy_string_from_user((char *)buffer, string, 40);
    if (result.cause || result.remaining != 17 || memcmp(buffer, limit - 24, 24)) return 0;

    if (arch_mmu_user_protect_resident_page(&space, address, ARCH_MMU_READ)) return 0;
    arch_mmu_flush_space_address(&space, address);
    result = aarch64_copy_to_user((void *)(uintptr_t)address, buffer, 8);
    if ((result.cause & 0x3fU) != 15 || result.remaining != 8) return 0;
    return !arch_mmu_switch_context(previous) && !arch_mmu_user_space_destroy(&space) &&
        physical_page_available(allocator) == pages;
}

static int prepare_worker(struct user_test *test, struct physical_page_allocator *allocator,
                          const struct kernel_elf64_image *image, struct arch_switch_context *boot,
                          unsigned seed, unsigned slot)
{
    if (!aarch64_user_space_create(allocator, &test->space) ||
        !load_image(&test->space, image, &test->frame) ||
        physical_page_allocate_order(allocator, KERNEL_STACK_ORDER, &test->stack) != PHYSICAL_PAGE_STATUS_OK)
        return 0;
    uint64_t guard = AARCH64_KERNEL_STACK_WINDOW_BASE + slot * AARCH64_KERNEL_STACK_SLOT_SIZE;
    uint64_t stack = guard + BOAROS_PAGE_SIZE;
    if (!arch_mmu_kernel_window_active() ||
        arch_mmu_kernel_window_map_pages(allocator, stack, test->stack, KERNEL_STACK_PAGES))
        return 0;
    test->stack_alias = stack;
    if (!(kernel_read_translation(guard) & 1) ||
        arch_mmu_kernel_window_map_pages(allocator, stack, test->stack, KERNEL_STACK_PAGES) !=
            ARCH_MMU_STATUS_CONFLICT ||
        (kernel_read_translation(stack) & UINT64_C(0x0000fffffffff001)) != test->stack ||
        (kernel_read_translation(stack + KERNEL_STACK_BYTES - BOAROS_PAGE_SIZE) &
            UINT64_C(0x0000fffffffff001)) != test->stack + KERNEL_STACK_BYTES - BOAROS_PAGE_SIZE)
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
                                   stack + KERNEL_STACK_BYTES,
                                   run_on_kernel_stack, test);
    test->worker.tp = (uintptr_t)test;
    return 1;
}

static void release_worker(struct user_test *test, struct physical_page_allocator *allocator)
{
    aarch64_user_forget_fpsimd(&test->fpsimd);
    if (test->space.root_address && arch_mmu_user_space_destroy(&test->space)) __builtin_trap();
    if (test->stack_alias &&
        (arch_mmu_kernel_window_unmap_pages(allocator, test->stack_alias, KERNEL_STACK_PAGES) ||
        !(kernel_read_translation(test->stack_alias) & 1))) __builtin_trap();
    if (test->stack && physical_page_release_order(allocator, test->stack, KERNEL_STACK_ORDER))
        __builtin_trap();
}

int aarch64_test_user(struct physical_page_allocator *allocator)
{
    struct kernel_read_source source;
    struct kernel_elf64_image image;
    size_t size = aarch64_test_elf_end - aarch64_test_elf_start;
    if (kernel_read_source_from_memory(aarch64_test_elf_start, size, &source) ||
        kernel_elf64_open(&source, &image) || image.header.machine != ARCH_ELF_MACHINE ||
        image.header.type != KERNEL_ELF64_TYPE_EXECUTABLE) return 0;
    if (!check_asid_reuse(allocator) || !check_sparse_retirement(allocator) || !check_tlbi_range(allocator) ||
        !check_native_user_copy(allocator) || !aarch64_test_mte_pages(allocator) || !aarch64_test_gcs_pages(allocator))
        return 0;

    struct user_test first = {0}, second = {0};
    struct arch_switch_context boot;
    uint64_t pages = physical_page_available(allocator);
    if (prepare_worker(&first, allocator, &image, &boot, 0x61, 0) &&
        prepare_worker(&second, allocator, &image, &boot, 0x72, 102)) {
        arch_context_switch(&boot, &first.worker);
        arch_context_switch(&boot, &second.worker);
        arch_context_switch(&boot, &first.worker);
        arch_context_switch(&boot, &second.worker);
    }
    release_worker(&second, allocator);
    release_worker(&first, allocator);
    if (!first.passed || !second.passed || pages != physical_page_available(allocator)) return 0;

    uint64_t mmfr3;
    __asm__ volatile("mrs %0, S3_0_C0_C7_3" : "=r"(mmfr3)); /* ID_AA64MMFR3_EL1 */
    if (mmfr3 & 15U) {
        uint64_t tcr2;
        __asm__ volatile("mrs %0, S3_0_C2_C0_3" : "=r"(tcr2));
        int pie = (tcr2 & (1U << 1)) != 0;
        if (pie != (((mmfr3 >> 8) & 15U) != 0)) return 0;
        if (pie) aarch64_virt_puts("AArch64 stage-1 indirect permissions checked\n");
    }
    aarch64_virt_puts("AArch64 EL0 ELF, demand paging, fork copy-on-write, block splitting and retirement passed\n");
    return 1;
}
