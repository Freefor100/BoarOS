#include <arch/aarch64/mmu.h>
#include <arch/aarch64/mte.h>
#include <arch/aarch64/tagged.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <kernel/page.h>
#include <kernel/task_state.h>

_Static_assert(AARCH64_MTE_TAGS_PER_PAGE * AARCH64_MTE_GRANULE == BOAROS_PAGE_SIZE,
               "allocation tags per base page");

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

void aarch64_mte_transfer_tags(void *address, unsigned char *tags, size_t count, int writing)
{
    unsigned char *granule = address;
    if (writing) {
        for (size_t i = 0; i < count; ++i, granule += AARCH64_MTE_GRANULE) {
            uint64_t tag = (uint64_t)(tags[i] & 15U) << 56;
            __asm__ volatile(".arch_extension memtag\n\tstg %0, [%1]"
                :: "r"(tag), "r"(granule) : "memory");
        }
        __asm__ volatile("dsb ishst" ::: "memory");
    } else {
        for (size_t i = 0; i < count; ++i, granule += AARCH64_MTE_GRANULE) {
            uint64_t tagged;
            __asm__ volatile(".arch_extension memtag\n\tldg %0, [%1]"
                : "=r"(tagged) : "r"(granule) : "memory");
            tags[i] = (tagged >> 56) & 15U;
        }
    }
}

int aarch64_mte_pack_page(const void *address, uint64_t *tags)
{
    uint64_t step = tag_block_size();
    const unsigned char *page = address;
    uint64_t nonzero = 0;
    /* LDGM places tags according to their offsets in a 256-byte group,
     * even on CPUs that transfer a smaller block per instruction. */
    for (size_t offset = 0; offset < BOAROS_PAGE_SIZE; offset += 256) {
        uint64_t packed = 0;
        for (size_t part = 0; part < 256; part += step) {
            uint64_t block;
            __asm__ volatile(".arch_extension memtag\n\tldgm %0, [%1]"
                : "=r"(block) : "r"(page + offset + part) : "memory");
            packed |= block;
        }
        *tags++ = packed;
        nonzero |= packed;
    }
    return nonzero != 0;
}

enum { GCR_RRND = 1U << 16, GCR_EXCLUDE_ALL = 0xffff };

static unsigned preferred_modes[BOAROS_MAX_CPUS] = {
    [0 ... BOAROS_MAX_CPUS-1] = AARCH64_MTE_ASYNC,
};

enum aarch64_mte_mode aarch64_mte_preferred_mode(unsigned cpu)
{
    return __atomic_load_n(&preferred_modes[cpu], __ATOMIC_RELAXED);
}

int aarch64_mte_set_preferred_mode(unsigned cpu, enum aarch64_mte_mode mode)
{
    if (mode == AARCH64_MTE_ASYMM && aarch64_user_mte_level() < 3) return -KERNEL_EINVAL;
    __atomic_store_n(&preferred_modes[cpu], mode, __ATOMIC_RELAXED);
    return 0;
}

void aarch64_mte_initialize_user_cpu(void)
{
    uint64_t sctlr;
    __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
    sctlr |= UINT64_C(1) << 42; /* ATA0 */
    uint64_t gcr = GCR_RRND | GCR_EXCLUDE_ALL;
    __asm__ volatile("msr S3_0_C1_C0_6, %0\n\tmsr S3_0_C5_C6_1, xzr\n\t"
                     "msr sctlr_el1, %1\n\tisb"
                     :: "r"(gcr), "r"(sctlr) : "memory");
}

void aarch64_mte_install_user_control(unsigned control)
{
    if (!aarch64_mte_storage_active()) return;
    struct kernel_cpu *cpu = kernel_cpu_current();
    unsigned logical = 0;
#if BOAROS_MAX_CPUS > 1
    logical = cpu->logical_id;
#endif
    unsigned mode = (control & AARCH64_PR_MTE_TCF_MASK) >> 1;
    if (mode == AARCH64_MTE_ASYMM) mode = aarch64_mte_preferred_mode(logical);
    control = (control & AARCH64_PR_MTE_TAG_MASK) | (mode << 1);
    unsigned previous = cpu->mte_user_control;
    if (control == previous) return;
    if ((control ^ previous) & AARCH64_PR_MTE_TCF_MASK) {
        uint64_t sctlr;
        __asm__ volatile("mrs %0, sctlr_el1" : "=r"(sctlr));
        sctlr = (sctlr & ~(UINT64_C(3) << 38)) | ((uint64_t)mode << 38);
        __asm__ volatile("msr sctlr_el1, %0" :: "r"(sctlr) : "memory");
    }
    if ((control ^ previous) & AARCH64_PR_MTE_TAG_MASK) {
        uint64_t excluded = ~(control >> AARCH64_PR_MTE_TAG_SHIFT) & GCR_EXCLUDE_ALL;
        uint64_t gcr = GCR_RRND | excluded;
        __asm__ volatile("msr S3_0_C1_C0_6, %0" :: "r"(gcr) : "memory"); /* GCR_EL1 */
    }
    __asm__ volatile("isb" ::: "memory");
    cpu->mte_user_control = control;
}

void aarch64_mte_capture_user_fault(struct kernel_task *task)
{
    uint64_t status;
    /* Complete the exiting task's accesses before testing the local status.
     * The scheduler can switch address spaces as soon as the trap dispatches. */
    __asm__ volatile("dsb ish\n\tisb\n\tmrs %0, S3_0_C5_C6_1" : "=r"(status) :: "memory");
    if (!(status & 1U)) return;
    __asm__ volatile("msr S3_0_C5_C6_1, xzr" ::: "memory");
    task->arch.mte_async_fault = 1;
}

int aarch64_mte_user_access_begin(int writing)
{
    unsigned mode = (kernel_cpu_current()->mte_user_control & AARCH64_PR_MTE_TCF_MASK) >> 1;
    /* Only synchronous faults are reported by user copies. In asymmetric
     * mode leave TCO set for stores so no kernel write can leave a user fault. */
    if (mode != AARCH64_MTE_SYNC && (writing || mode != AARCH64_MTE_ASYMM)) return 0;
    uint64_t previous;
    __asm__ volatile(".arch_extension memtag\n\tmrs %0, tco\n\tmsr tco, #0"
        : "=r"(previous) :: "memory");
    return previous != 0;
}
