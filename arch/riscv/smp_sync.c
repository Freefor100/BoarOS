#include <arch/riscv/smp.h>
#if BOAROS_MAX_CPUS > 1
#include <arch/riscv/sbi.h>
#include <arch/riscv/mmu_context.h>
#include <kernel/page.h>

static uint32_t remote_targets(uint32_t targets, int kernel, int translations,
    const char *stage)
{
    struct kernel_cpu *local = kernel_cpu_current();
    if (!kernel) {
        targets &= ~(1U << local->logical_id);
        if (!targets) return 0;
    }
    uint32_t remote = 0;
    for (unsigned i = 0; i < BOAROS_MAX_CPUS; i++) {
        if (!kernel && !(targets & (1U << i))) continue;
        struct kernel_cpu *cpu = riscv_smp_cpu(i);
        if (!cpu) break;
        if (cpu == local) continue;
        unsigned state = __atomic_load_n(&cpu->state, __ATOMIC_ACQUIRE);
        if (state != KERNEL_CPU_ONLINE) {
            /* A stopping hart fences every translation before QUIESCING.
             * Its sticky ASID history may remain in an MM after that point. */
            if (kernel || (translations && state >= KERNEL_CPU_QUIESCING)) continue;
            riscv_smp_fail(stage, -1);
        }
        remote |= 1U << i;
    }
    return remote;
}

static void sync_remote(uint32_t targets, uint64_t address, uint64_t size,
    int translations, int instructions, const char *tlb_stage, const char *instruction_stage)
{
    struct kernel_cpu *local = kernel_cpu_current();
    while (targets) {
        unsigned first = 0;
        while (!(targets & (1U << first))) first++;
        /* Aligned windows also avoid SBI's special base=-1 broadcast value,
         * even when a real hart ID occupies the top unsigned-long bit. */
        uint64_t base = riscv_smp_cpu(first)->hardware_id & ~UINT64_C(63);
        uint64_t mask = 0;
        for (unsigned logical = first; logical < BOAROS_MAX_CPUS; logical++) {
            if (!(targets & (1U << logical))) continue;
            uint64_t hart = riscv_smp_cpu(logical)->hardware_id;
            if ((hart & ~UINT64_C(63)) == base) {
                mask |= UINT64_C(1) << (hart - base);
                targets &= ~(1U << logical);
            }
        }
        if (translations) {
            long error = sbi_remote_sfence(mask, base, address, size);
            if (error) riscv_smp_rfence_fail(tlb_stage, error, mask, base);
            local->rfence_requests++;
        }
        if (instructions) {
            long error = sbi_remote_fence_i(mask, base);
            if (error) riscv_smp_rfence_fail(instruction_stage, error, mask, base);
            local->rfence_requests++;
        }
    }
}

void riscv_smp_sync_kernel(uint64_t address, uint64_t size)
{
    uintptr_t irq = arch_interrupt_save();
    struct kernel_cpu *local = kernel_cpu_current();
    if (local->raw_locks) __builtin_trap();
    uint32_t remote = remote_targets(0, 1, 1, 0);
    riscv_mmu_flush_kernel_range(address, size);
    arch_interrupt_restore(irq);
    sync_remote(remote, address, size, 1, 0, "RFENCE", 0);
}

void riscv_smp_sync_instructions(uint32_t targets)
{
    struct kernel_cpu *local = kernel_cpu_current();
    if (local->raw_locks || !local->preempt_depth ||
        (targets & ~((1U << BOAROS_MAX_CPUS)-1U))) __builtin_trap();
    uint32_t remote = remote_targets(targets, 0, 0, "ICACHE-inactive-target");
    riscv_mmu_instruction_publish_barrier();
    riscv_mmu_sync_instructions();
    sync_remote(remote, 0, 0, 0, 1, 0, "ICACHE-FENCE.I");
}

/* Only callers already running with interrupts disabled may join. Each
 * hart owns one address until every accepting hart has acknowledged it.
 * SFENCE.VMA with rs2=x0 covers that VA for all address spaces on the hart,
 * so a simultaneous sender need not have the same active user root. */
#define SYNC_OPEN UINT32_C(0x80000000)
static struct page_sync {
    uint64_t address;
    uint32_t inbox, acked;
} __attribute__((aligned(64))) syncing[BOAROS_MAX_CPUS];
static void concurrent_user_fence(struct kernel_cpu *local,uint32_t remote,uint64_t address)
{
    struct page_sync *mine=&syncing[local->logical_id];
    uint32_t accepted=0,bit=1U<<local->logical_id;
    /* Publishing our bit on a peer releases the address and the earlier
     * page-table write. Its exchange either takes that bit or closes the
     * inbox first, in which case firmware remains responsible. */
    mine->address=address;
    __atomic_store_n(&mine->acked,0,__ATOMIC_RELAXED);
    __atomic_store_n(&mine->inbox,SYNC_OPEN,__ATOMIC_RELEASE);
    for (unsigned i=0;i<BOAROS_MAX_CPUS;i++) if (remote & (1U<<i)) {
        uint32_t *inbox=&syncing[i].inbox;
        unsigned old=__atomic_load_n(inbox,__ATOMIC_RELAXED);
        while (old & SYNC_OPEN) {
            if (__atomic_compare_exchange_n(inbox,&old,old|bit,1,__ATOMIC_ACQ_REL,__ATOMIC_RELAXED)) {
                accepted|=1U<<i;
                break;
            }
        }
    }
    riscv_mmu_flush_address(address);
    if (remote!=accepted)
        sync_remote(remote&~accepted,address,BOAROS_PAGE_SIZE,1,0,"MM-RFENCE",NULL);
    /* Close and service all accepted requests before waiting for ours.
     * Reciprocal senders can therefore always make progress, even while
     * supervisor interrupts are masked. No request survives a return. */
    uint32_t arrivals=__atomic_exchange_n(&mine->inbox,0,__ATOMIC_ACQUIRE)&~SYNC_OPEN;
    for (unsigned i=0;i<BOAROS_MAX_CPUS;i++) if (arrivals & (1U<<i)) {
        riscv_mmu_flush_address(syncing[i].address);
        __atomic_fetch_or(&syncing[i].acked,bit,__ATOMIC_RELEASE);
    }
    while (__atomic_load_n(&mine->acked,__ATOMIC_ACQUIRE)!=accepted) {}
}

void riscv_smp_sync_user(uint32_t targets, uint64_t address, uint64_t size,
    int instructions)
{
    /* The hart excluded from the remote mask must perform the local fence.
     * Restore interrupts before issuing firmware requests. */
    int reciprocal = !arch_interrupt_is_enabled();
    uintptr_t irq = arch_interrupt_save();
    struct kernel_cpu *local = kernel_cpu_current();
    if (local->raw_locks || (targets & ~((1U << BOAROS_MAX_CPUS) - 1U))) __builtin_trap();
    uint32_t remote = remote_targets(targets, 0, 1, "MM-inactive-target");
    if (remote && reciprocal && !instructions && size==BOAROS_PAGE_SIZE) {
        concurrent_user_fence(local,remote,address);
        arch_interrupt_restore(irq);
        return;
    }
    if (size == BOAROS_PAGE_SIZE) riscv_mmu_flush_address(address);
    else riscv_mmu_flush_all();
    if (instructions) {
        riscv_mmu_instruction_publish_barrier();
        riscv_mmu_sync_instructions();
    }
    arch_interrupt_restore(irq);
    sync_remote(remote, address, size, 1, instructions, "MM-RFENCE", "MM-FENCE.I");
}
#endif
