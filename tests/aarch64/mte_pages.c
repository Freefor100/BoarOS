#include <arch/aarch64/mmu.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/user.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <platform/aarch64_virt.h>
#include <string.h>

extern unsigned char aarch64_test_mte_write[], aarch64_test_mte_read[], aarch64_test_mte_end[];

static int fail(const char *step)
{
    aarch64_virt_puts("AArch64 MTE test failed at ");
    aarch64_virt_puts(step);
    aarch64_virt_puts("\n");
    return 0;
}

static uint64_t tagged(uint64_t address, unsigned tag)
{
    return (address & ~(UINT64_C(15) << 56)) | ((uint64_t)tag << 56);
}

static unsigned read_tag(uint64_t physical)
{
    uintptr_t address = (uintptr_t)aarch64_direct_pointer(physical);
    __asm__ volatile(".arch_extension memtag\n\tldg %0, [%0]" : "+r"(address) :: "memory");
    return (address >> 56) & 15U;
}

static void assign_tag(uint64_t physical, unsigned tag)
{
    uintptr_t address = (uintptr_t)aarch64_direct_pointer(physical);
    __asm__ volatile(".arch_extension memtag\n\tstg %0, [%1]\n\tdsb ishst"
        :: "r"(tagged(address, tag)), "r"(address) : "memory");
}

static uint64_t context(const struct arch_mmu_user_space *space)
{
    return space->root_address | ((uint64_t)space->asid << AARCH64_ASID_SHIFT);
}

static int user_tag_access(struct arch_mmu_user_space *space, struct aarch64_fpsimd_state *fpsimd,
    uint64_t entry, uint64_t pointer, int expected_fault)
{
    struct aarch64_user_frame frame = {.pc = entry, .x = {pointer}};
    aarch64_user_resume(&frame, context(space), fpsimd);
    if (expected_fault)
        return ((frame.esr >> 26) & 63U) == 0x24 && (frame.esr & 63U) == 0x11 &&
            (frame.far & ((UINT64_C(1) << 60) - 1)) == (pointer & ((UINT64_C(1) << 60) - 1));
    return (frame.esr >> 26) == 0x15 && frame.x[8] == 0x61 && frame.x[1] == 0x57;
}

static int user_tag_pages(struct physical_page_allocator *allocator, struct arch_mmu_user_space *space,
    struct aarch64_fpsimd_state *fpsimd)
{
    const uint64_t code_va = 0x4000, user_va = 0x8000, alias_va = 0x9000;
    const uint32_t rw = ARCH_MMU_READ | ARCH_MMU_WRITE;
    const uint32_t tagged_rw = rw | ARCH_MMU_MTE;
    const uint64_t last = BOAROS_PAGE_SIZE - 16;
    uint64_t code, page, copy;
    if (physical_page_allocate(allocator, &code) || physical_page_allocate(allocator, &page)) return fail("allocate");
    size_t length = (uintptr_t)aarch64_test_mte_end - (uintptr_t)aarch64_test_mte_write;
    void *code_bytes = aarch64_direct_pointer(code);
    memcpy(code_bytes, aarch64_test_mte_write, length);
    uint64_t read_entry = code_va + ((uintptr_t)aarch64_test_mte_read - (uintptr_t)aarch64_test_mte_write);
    if (arch_mmu_user_map_owned_page(space, code_va, code, ARCH_MMU_READ | ARCH_MMU_EXECUTE)) return fail("map code");
    arch_mmu_sync_instructions();

    /* An allocation can retain tags written by its preceding owner, even
     * though the allocator marked the new owner as uninitialized. */
    assign_tag(page, 4);
    assign_tag(page + last, 5);
    memset(aarch64_direct_pointer(page), 0x57, BOAROS_PAGE_SIZE);
    if (arch_mmu_user_map_owned_page(space, user_va, page, rw) ||
        arch_mmu_user_protect_resident_page(space, user_va, tagged_rw) ||
        arch_mmu_switch_context(context(space)) || read_tag(page) || read_tag(page + last)) return fail("initialize tags");
    aarch64_user_sync_translations(space, user_va, BOAROS_PAGE_SIZE);
    if (!user_tag_access(space, fpsimd, code_va, tagged(user_va, 9), 0) ||
        !user_tag_access(space, fpsimd, code_va, tagged(user_va + last, 3), 0) ||
        read_tag(page) != 9 || read_tag(page + last) != 3) return fail("EL0 tag stores");
    if (!user_tag_access(space, fpsimd, read_entry, tagged(user_va, 10), 1)) return fail("EL0 tag fault");

    if (physical_page_acquire(allocator, page) ||
        arch_mmu_user_map_owned_page(space, alias_va, page, tagged_rw) ||
        !user_tag_access(space, fpsimd, read_entry, tagged(alias_va, 9), 0)) return fail("live alias");
    if (arch_mmu_user_mark_cow_page(space, user_va)) return fail("mark COW");
    aarch64_user_sync_translations(space, user_va, BOAROS_PAGE_SIZE);
    uint64_t cookie, old_physical;
    if (arch_mmu_user_cow_snapshot(space, user_va, &cookie, &old_physical) || old_physical != page ||
        physical_page_allocate(allocator, &copy)) return fail("prepare COW");
    memcpy(aarch64_direct_pointer(copy), aarch64_direct_pointer(page), BOAROS_PAGE_SIZE);
    struct kernel_mm_retirement retired = {0};
    if (arch_mmu_user_cow_commit(space, user_va, cookie, copy, rw, &retired) ||
        retired.count != 1 || read_tag(copy) != 9 || read_tag(copy + last) != 3) return fail("copy tags");
    kernel_mm_retirement_release(allocator, &retired);

    if (!user_tag_access(space, fpsimd, code_va, tagged(user_va, 11), 0) ||
        read_tag(copy) != 11 || read_tag(page) != 9) return fail("separate COW tags");
    if (arch_mmu_user_protect_resident_page(space, user_va, 0) ||
        arch_mmu_user_protect_resident_page(space, user_va, rw)) return fail("restore permissions");
    aarch64_user_sync_translations(space, user_va, BOAROS_PAGE_SIZE);
    if (!user_tag_access(space, fpsimd, read_entry, tagged(user_va, 11), 0) ||
        !user_tag_access(space, fpsimd, read_entry, tagged(alias_va, 9), 0)) return fail("tag access after protect");
    return 1;
}

static int compound_tag_lifetime(struct physical_page_allocator *allocator)
{
    uint64_t block;
    if (physical_page_allocate_order_nosleep(allocator, ARCH_MMU_HUGE_ORDER, &block)) return 0;
    uint64_t last = block + ARCH_MMU_HUGE_SIZE - BOAROS_PAGE_SIZE;
    aarch64_physical_prepare_mte_tags(allocator, block, ARCH_MMU_HUGE_ORDER);
    assign_tag(block, 4);
    assign_tag(last, 12);
    physical_page_mark_thp(allocator, block);
    physical_page_split_thp(allocator, block, ARCH_MMU_HUGE_ORDER);
    aarch64_physical_prepare_mte_tags(allocator, last, 0);
    aarch64_physical_prepare_mte_tags(allocator, block, 0);
    if (read_tag(last) != 12 || read_tag(block) != 4) return 0;
    /* The other base-page owners prevent coalescing. The returned page
     * stays at the order-zero free-list head until we take it again. */
    uint64_t reused;
    if (physical_page_release(allocator, block) || physical_page_allocate_order_nosleep(allocator, 0, &reused) ||
        reused != block) return 0;
    aarch64_physical_prepare_mte_tags(allocator, reused, 0);
    if (read_tag(reused)) return 0;
    for (uint64_t page = block; page < block + ARCH_MMU_HUGE_SIZE; page += BOAROS_PAGE_SIZE)
        if (physical_page_release(allocator, page)) return 0;
    return 1;
}

int aarch64_test_mte_pages(struct physical_page_allocator *allocator)
{
    if (!aarch64_mte_storage_active()) return 1;
    uint64_t pages = physical_page_available(allocator);
    uint64_t old_sctlr, old_context = arch_mmu_current_context();
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(old_sctlr));
    /* ATA0 enables EL0 tag access. TCF0=1 generates synchronous faults. */
    uint64_t sctlr = (old_sctlr & ~(UINT64_C(3) << 38)) | (UINT64_C(1) << 42) | (UINT64_C(1) << 38);
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(sctlr) : "memory");
    struct arch_mmu_user_space space = {0};
    struct aarch64_fpsimd_state fpsimd = {0};
    int passed = aarch64_user_space_create(allocator, &space) && user_tag_pages(allocator, &space, &fpsimd);
    aarch64_user_forget_fpsimd(&fpsimd);
    __asm__ volatile("msr sctlr_el1, %0\n\tisb" :: "r"(old_sctlr) : "memory");
    if (!passed) return 0;
    if (arch_mmu_switch_context(old_context) || arch_mmu_user_space_destroy(&space)) return fail("destroy address space");
    if (!compound_tag_lifetime(allocator)) return fail("compound tag lifetime");
    if (physical_page_available(allocator) != pages) return fail("allocation accounting");
    aarch64_virt_puts("AArch64 MTE allocation tags, aliases, COW, compound split and reuse passed\n");
    return 1;
}
