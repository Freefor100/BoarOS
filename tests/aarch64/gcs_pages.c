#include <arch/aarch64/gcs.h>
#include <arch/aarch64/mmu.h>
#include <arch/aarch64/uaccess.h>
#include <arch/aarch64/user.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/raw_lock.h>
#include <platform/aarch64_virt.h>
#include <string.h>

extern unsigned char aarch64_test_gcs_start[], aarch64_test_gcs_store[], aarch64_test_gcs_load[];
extern unsigned char aarch64_test_gcs_call[], aarch64_test_gcs_after_call[], aarch64_test_gcs_ret[];
extern unsigned char aarch64_test_gcs_end[];

static const uint64_t code_address = 0x4000, stack_address = 0x8000, data_address = 0x9000;
static const uint32_t stack_permissions = ARCH_MMU_READ | ARCH_MMU_GCS | ARCH_MMU_GCS_ACCESS;
static const uint64_t first_value = 0xc512, second_value = 0xc713;
static const uint64_t store_mode = AARCH64_GCSCRE0_NTR | AARCH64_GCSCRE0_STREN;
static const uint64_t return_mode = AARCH64_GCSCRE0_NTR | AARCH64_GCSCRE0_PCRSEL |
    AARCH64_GCSCRE0_RVCHKEN;

static int fail(const char *step)
{
    aarch64_virt_puts("AArch64 control-stack page test failed at ");
    aarch64_virt_puts(step);
    aarch64_virt_puts("\n");
    return 0;
}

static uint64_t instruction(const unsigned char *label)
{
    return code_address + ((uintptr_t)label - (uintptr_t)aarch64_test_gcs_start);
}

static void enter(const struct arch_mmu_user_space *space, struct aarch64_fpsimd_state *fpsimd,
                  struct aarch64_user_frame *frame)
{
    uint64_t context;
    if (arch_mmu_user_space_context(space, &context)) __builtin_trap();
    aarch64_user_resume(frame, context, fpsimd);
}

static int data_abort(const struct aarch64_user_frame *frame, uint64_t address,
                      unsigned status, int guarded)
{
    if (((frame->esr >> 26) & 63U) != 0x24 || (frame->esr & 0x7f) != status ||
        !!(frame->esr & AARCH64_ESR_GCS) != guarded || frame->far != address)
        return 0;
    uint64_t decoded_address;
    uint32_t access;
    return !guarded ||
        (aarch64_user_fault_request(frame, &decoded_address, &access) &&
         decoded_address == address && access == ARCH_MMU_GCS_ACCESS);
}

static int reached_svc(const struct aarch64_user_frame *frame, uint64_t number)
{
    return frame->esr >> 26 == 0x15 && frame->x[8] == number;
}

static int store_value(const struct arch_mmu_user_space *space, struct aarch64_fpsimd_state *fpsimd,
                       uint64_t value)
{
    struct aarch64_user_frame frame = {
        .pc = instruction(aarch64_test_gcs_store), .x = {stack_address, value},
    };
    enter(space, fpsimd, &frame);
    return reached_svc(&frame, 0x62) && frame.x[2] == value;
}

static int check_native_copy(const struct arch_mmu_user_space *space)
{
    uint64_t context, previous = arch_mmu_current_context();
    if (arch_mmu_user_space_context(space, &context) || arch_mmu_switch_context(context))
        return 0;
    void *stack = (void *)(uintptr_t)stack_address;
    uint64_t value = 0;
    struct aarch64_uaccess_result read = aarch64_copy_from_user(&value, stack, sizeof(value));
    struct aarch64_uaccess_result write = aarch64_copy_to_user(stack, &second_value, sizeof(second_value));
    if (arch_mmu_switch_context(previous)) __builtin_trap();
    return !read.remaining && !read.cause && value == first_value &&
        write.remaining == sizeof(second_value) && (write.cause & 63U) == 0x0f;
}

static int check_permissions(struct arch_mmu_user_space *space, struct aarch64_fpsimd_state *fpsimd)
{
    uint64_t physical;
    const uint32_t read_write = ARCH_MMU_READ | ARCH_MMU_WRITE;
    size_t code_size = (uintptr_t)aarch64_test_gcs_end - (uintptr_t)aarch64_test_gcs_start;
    if (arch_mmu_user_map_zeroed_page(space, code_address, ARCH_MMU_READ | ARCH_MMU_EXECUTE) ||
        arch_mmu_user_space_populate(space, code_address, aarch64_test_gcs_start, code_size) ||
        arch_mmu_user_map_zeroed_page(space, data_address, read_write) ||
        arch_mmu_user_map_zeroed_page(space, stack_address, stack_permissions) ||
        arch_mmu_user_base_page(space, stack_address, ARCH_MMU_WRITE, &physical) ||
        !arch_mmu_user_base_page(space, stack_address, ARCH_MMU_READ, &physical))
        return fail("map code and data");

    aarch64_gcs_set_user_mode(store_mode);
    struct aarch64_user_frame frame = {.pc = code_address, .x = {stack_address, first_value}};
    enter(space, fpsimd, &frame);
    if (!data_abort(&frame, stack_address, 0x4f, 0) ||
        !store_value(space, fpsimd, first_value) ||
        *(uint64_t *)aarch64_direct_pointer(physical) != first_value)
        return fail("ordinary and guarded stores");
    if (!check_native_copy(space))
        return fail("ordinary kernel copies to a user stack");

    frame = (struct aarch64_user_frame){
        .pc = instruction(aarch64_test_gcs_store), .x = {data_address, second_value},
    };
    enter(space, fpsimd, &frame);
    if (!data_abort(&frame, data_address, 0x4f, 1))
        return fail("guarded store to an ordinary page");

    if (arch_mmu_user_protect_resident_page(space, data_address, stack_permissions) !=
            ARCH_MMU_STATUS_INVALID ||
        arch_mmu_user_protect_resident_page(space, stack_address, ARCH_MMU_EXECUTE) !=
            ARCH_MMU_STATUS_INVALID ||
        arch_mmu_user_protect_resident_page(space, stack_address, 0))
        return fail("revoke access without changing the mapping type");
    aarch64_user_sync_translations(space, stack_address, BOAROS_PAGE_SIZE);
    frame = (struct aarch64_user_frame){
        .pc = instruction(aarch64_test_gcs_load), .x = {stack_address},
    };
    enter(space, fpsimd, &frame);
    if (!data_abort(&frame, stack_address, 0x07, 0) ||
        arch_mmu_user_protect_resident_page(space, stack_address, stack_permissions))
        return fail("restore permissions");
    aarch64_user_sync_translations(space, stack_address, BOAROS_PAGE_SIZE);
    return store_value(space, fpsimd, first_value) || fail("guarded store after restoring permissions");
}

static int fork_policy(void *unused, uint64_t address)
{
    (void)unused;
    return address == stack_address ? ARCH_MMU_FORK_PRIVATE : ARCH_MMU_FORK_SHARED;
}

static int check_fork(struct arch_mmu_user_space *parent, struct arch_mmu_user_space *child,
                      struct aarch64_fpsimd_state *fpsimd)
{
    struct kernel_raw_rwlock metadata;
    kernel_raw_rwlock_init(&metadata, KERNEL_RAW_RANK_MM);
    int changed;
    if (arch_mmu_user_space_fork_prepare(child, parent, fork_policy, NULL, NULL) ||
        arch_mmu_user_space_fork_commit(parent, child, &metadata, fork_policy, NULL, &changed) || !changed)
        return fail("fork shared stack");
    aarch64_user_sync_translations(parent, stack_address, BOAROS_PAGE_SIZE);

    struct aarch64_user_frame frame = {
        .pc = instruction(aarch64_test_gcs_store), .x = {stack_address, second_value},
    };
    struct aarch64_user_frame child_frame = frame;
    enter(parent, fpsimd, &frame);
    enter(child, fpsimd, &child_frame);
    if (!data_abort(&frame, stack_address, 0x4f, 1) ||
        !data_abort(&child_frame, stack_address, 0x4f, 1))
        return fail("guarded stores require copy-on-write in both spaces");

    aarch64_gcs_set_user_pointer(stack_address);
    aarch64_gcs_set_user_mode(return_mode);
    frame = (struct aarch64_user_frame){.pc = instruction(aarch64_test_gcs_ret)};
    enter(child, fpsimd, &frame);
    aarch64_gcs_set_user_mode(store_mode);
    if (!data_abort(&frame, stack_address, 0x0f, 1))
        return fail("guarded returns also require copy-on-write");

    struct kernel_mm_leaf leaf;
    uint64_t replacement;
    struct physical_page_allocator *allocator = parent->allocator;
    if (arch_mmu_user_leaf_snapshot(parent, stack_address, &leaf) || !leaf.cow ||
        leaf.permissions != (ARCH_MMU_READ | ARCH_MMU_GCS | ARCH_MMU_USER) ||
        physical_page_allocate(allocator, &replacement))
        return fail("prepare a private copy");
    memcpy(aarch64_direct_pointer(replacement), aarch64_direct_pointer(leaf.physical_address), BOAROS_PAGE_SIZE);
    struct kernel_mm_retirement retired = {0};
    if (arch_mmu_user_cow_commit(parent, stack_address, leaf.cookie, replacement, stack_permissions, &retired)) {
        if (physical_page_release(allocator, replacement)) __builtin_trap();
        return fail("publish the private stack");
    }
    if (retired.count != 1 || retired.pages[0] != leaf.physical_address) __builtin_trap();
    kernel_mm_retirement_release(allocator, &retired);
    if (!store_value(parent, fpsimd, second_value) ||
        *(uint64_t *)aarch64_direct_pointer(leaf.physical_address) != first_value ||
        *(uint64_t *)aarch64_direct_pointer(replacement) != second_value)
        return fail("keep parent and child writes separate");

    if (arch_mmu_user_cow_commit(child, stack_address, leaf.cookie, KERNEL_MM_NO_PAGE, stack_permissions, &retired))
        return fail("restore guarded access to sole owner");
    aarch64_user_sync_translations(child, stack_address, BOAROS_PAGE_SIZE);
    return store_value(child, fpsimd, first_value) || fail("guarded store after in-place upgrade");
}

static int check_returns(struct arch_mmu_user_space *space, struct aarch64_fpsimd_state *fpsimd)
{
    const uint64_t top = stack_address + BOAROS_PAGE_SIZE;
    aarch64_gcs_set_user_pointer(top);
    aarch64_gcs_set_user_mode(return_mode);
    struct aarch64_user_frame frame = {.pc = instruction(aarch64_test_gcs_call)};
    enter(space, fpsimd, &frame);
    uint64_t physical;
    if (!reached_svc(&frame, 0x63) || aarch64_gcs_user_pointer() != top ||
        !arch_mmu_user_base_page(space, stack_address, ARCH_MMU_READ, &physical))
        return fail("protected BL and RET");
    const uint64_t *record = aarch64_direct_pointer(physical + BOAROS_PAGE_SIZE - sizeof(*record));
    if (*record != instruction(aarch64_test_gcs_after_call))
        return fail("protected return address");

    aarch64_gcs_set_user_pointer(top - sizeof(*record));
    frame = (struct aarch64_user_frame){.pc = instruction(aarch64_test_gcs_ret)};
    enter(space, fpsimd, &frame);
    return ((frame.esr >> 26) & 63U) == 0x2d || fail("reject mismatching RET");
}

int aarch64_test_gcs_pages(struct physical_page_allocator *allocator)
{
    uint64_t pages = physical_page_available(allocator);
    struct arch_mmu_user_space parent = {0}, child = {0};
    struct aarch64_fpsimd_state fpsimd = {0};
    if (!aarch64_user_space_create(allocator, &parent)) return fail("address space");
    int supported = aarch64_mmu_gcs_available();
    int passed;
    if (supported) {
        passed = check_permissions(&parent, &fpsimd) && check_fork(&parent, &child, &fpsimd) &&
            check_returns(&parent, &fpsimd);
        aarch64_gcs_set_user_pointer(0);
        aarch64_gcs_set_user_mode(AARCH64_GCSCRE0_NTR);
        aarch64_user_forget_fpsimd(&fpsimd);
    } else {
        passed = arch_mmu_user_map_zeroed_page(&parent, stack_address, stack_permissions) ==
            ARCH_MMU_STATUS_INVALID;
    }
    if ((child.root_address && arch_mmu_user_space_destroy(&child)) ||
        arch_mmu_user_space_destroy(&parent) || physical_page_available(allocator) != pages)
        return fail("release address spaces");
    if (supported && passed)
        aarch64_virt_puts("AArch64 guarded control-stack pages, COW and return checks passed\n");
    return passed;
}
