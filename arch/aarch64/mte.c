#include <arch/aarch64/mmu.h>
#include <arch/aarch64/mte.h>
#include <kernel/page.h>

int aarch64_cpu_has_mte_storage(void)
{
    uint64_t pfr1;
    __asm__ volatile("mrs %0, id_aa64pfr1_el1" : "=r"(pfr1));
    return ((pfr1 >> 8) & 15U) >= 2; /* MTE2 supplies allocation tags on Normal-Tagged pages. */
}

static uint64_t tag_block_size(void)
{
    uint64_t gmid;
    __asm__ volatile("mrs %0, S3_1_C0_C0_4" : "=r"(gmid)); /* GMID_EL1.BS */
    uint64_t size = UINT64_C(4) << (gmid & 15U);
    if (size > BOAROS_PAGE_SIZE) __builtin_trap();
    return size;
}

void aarch64_mte_clear_tags(uint64_t physical, uint64_t size)
{
    uint64_t step = tag_block_size();
    uintptr_t destination = (uintptr_t)aarch64_direct_pointer(physical);
    for (uint64_t offset = 0; offset < size; offset += step)
        __asm__ volatile(".arch_extension memtag\n\tstgm xzr, [%0]" :: "r"(destination + offset) : "memory");
    __asm__ volatile("dsb ishst" ::: "memory");
}

void aarch64_mte_copy_tags(uint64_t destination, uint64_t source, uint64_t size)
{
    uint64_t step = tag_block_size();
    uintptr_t to = (uintptr_t)aarch64_direct_pointer(destination);
    uintptr_t from = (uintptr_t)aarch64_direct_pointer(source);
    for (uint64_t offset = 0; offset < size; offset += step) {
        uint64_t tags;
        __asm__ volatile(".arch_extension memtag\n\tldgm %0, [%1]\n\tstgm %0, [%2]"
            : "=&r"(tags) : "r"(from + offset), "r"(to + offset) : "memory");
    }
    __asm__ volatile("dsb ishst" ::: "memory");
}
