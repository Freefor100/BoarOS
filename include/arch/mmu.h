#ifndef BOAROS_ARCH_MMU_H
#define BOAROS_ARCH_MMU_H
#include <kernel/page.h>
#include <string.h>
#if defined(BOAROS_ARCH_LOONGARCH)
#include <arch/loongarch/mmu.h>
#elif defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/mmu.h>
#else
#include <arch/riscv/sv39.h>
#include <arch/riscv/mmu_context.h>
#include <arch/riscv/smp.h>
#define ARCH_MMU_STATE_ACTIVE RISCV_SV39_STATE_ACTIVE
#define arch_mmu_page_table riscv_sv39_page_table
#define arch_mmu_user_space_init riscv_sv39_user_space_init
#define arch_mmu_user_space_populate riscv_sv39_user_space_populate
#define arch_mmu_switch_context riscv_sv39_switch_satp
#define arch_mmu_kernel_window_active riscv_sv39_kernel_window_active
#define arch_mmu_kernel_window_map riscv_sv39_kernel_window_map
#define arch_mmu_kernel_window_unmap riscv_sv39_kernel_window_unmap
#define arch_mmu_kernel_window_map_pages riscv_sv39_kernel_window_map_pages
#define arch_mmu_kernel_window_unmap_pages riscv_sv39_kernel_window_unmap_pages
#define arch_mmu_secret_page_supported riscv_sv39_secret_page_supported
#define arch_mmu_secret_page_protect riscv_sv39_secret_page_protect
#define arch_mmu_secret_page_restore riscv_sv39_secret_page_restore
#define arch_mmu_current_context riscv_sv39_current_context
#define arch_mmu_mapping riscv_sv39_mapping
#define arch_mmu_status riscv_sv39_status
#define arch_mmu_user_discard_owned_page riscv_sv39_user_discard_owned_page
#define arch_mmu_user_lookup riscv_sv39_user_lookup
#define arch_mmu_user_leaf_snapshot riscv_sv39_user_leaf_snapshot
#define arch_mmu_user_leaf_probe riscv_sv39_user_leaf_probe
#define arch_mmu_user_leaf_probe_slot riscv_sv39_user_leaf_probe_slot
#define arch_mmu_user_empty_window riscv_sv39_user_empty_window
#define arch_mmu_user_leaf_missing_order riscv_sv39_user_leaf_missing_order
#define arch_mmu_user_map_prepared_order riscv_sv39_user_map_prepared_order
#define arch_mmu_user_cow_commit_order riscv_sv39_user_cow_commit_order
#define arch_mmu_user_map_cow_page riscv_sv39_user_map_cow_page
#define arch_mmu_user_map_owned_page riscv_sv39_user_map_owned_page
#define arch_mmu_user_map_zeroed_page riscv_sv39_user_map_zeroed_page
#define arch_mmu_user_protect_owned_page riscv_sv39_user_protect_owned_page
#define arch_mmu_user_protect_resident_page riscv_sv39_user_protect_resident_page
#define arch_mmu_user_protect_batch riscv_sv39_user_protect_batch
#define arch_mmu_user_protect_owned_range riscv_sv39_user_protect_owned_range
#define arch_mmu_user_resolve_cow riscv_sv39_user_resolve_cow
#define arch_mmu_user_space riscv_sv39_user_space
#define arch_mmu_user_space_context riscv_sv39_user_space_satp
#define arch_mmu_user_space_destroy riscv_sv39_user_space_destroy
#define arch_mmu_user_space_fork riscv_sv39_user_space_fork
#define arch_mmu_user_space_move riscv_sv39_user_space_move
#define arch_mmu_user_unmap_owned_range riscv_sv39_user_unmap_owned_range
#define arch_mmu_user_detach_range riscv_sv39_user_detach_range
#define arch_mmu_user_leaf_missing riscv_sv39_user_leaf_missing
#define arch_mmu_user_prepare_move riscv_sv39_user_prepare_move
#define arch_mmu_user_move_leaf riscv_sv39_user_move_leaf
#define arch_mmu_user_thp_base_entry riscv_sv39_user_thp_base_entry
#define arch_mmu_user_thp_install_split riscv_sv39_user_thp_install_split
#define arch_mmu_user_map_prepared_page riscv_sv39_user_map_prepared_page
#define arch_mmu_user_install_anon_slot riscv_sv39_user_install_anon_slot
#define arch_mmu_user_cow_snapshot riscv_sv39_user_cow_snapshot
#define arch_mmu_user_cow_commit riscv_sv39_user_cow_commit
#define arch_mmu_user_cow_upgrade riscv_sv39_user_cow_upgrade
#define arch_mmu_user_cow_replace_prepared riscv_sv39_user_cow_replace_prepared
#define arch_mmu_user_next_owned riscv_sv39_user_next_owned
#define arch_mmu_user_next_owned_run riscv_sv39_user_next_owned_run
#define arch_mmu_user_owned_snapshot riscv_sv39_user_owned_snapshot
#define arch_mmu_user_space_fork_commit(parent, child, metadata, policy, context, changed) \
    riscv_sv39_user_space_fork_commit((parent), (child), (metadata), (changed))
#define arch_mmu_user_map_owned_window riscv_sv39_user_map_owned_window
#define arch_mmu_user_map_required_window riscv_sv39_user_map_required_window
#define arch_mmu_user_mark_cow_page riscv_sv39_user_mark_cow_page
#define arch_mmu_user_space_fork_prepare riscv_sv39_user_space_fork_prepare
#define ARCH_MMU_FORK_PRIVATE RISCV_SV39_FORK_PRIVATE
#define ARCH_MMU_FORK_SHARED RISCV_SV39_FORK_SHARED
#define ARCH_MMU_FORK_SKIP RISCV_SV39_FORK_SKIP
#define ARCH_MMU_EXECUTE RISCV_SV39_EXECUTE
#define ARCH_MMU_PAGE_SIZE RISCV_SV39_PAGE_SIZE_4K
#define ARCH_MMU_HUGE_ORDER 9U
#define ARCH_MMU_HUGE_SIZE RISCV_SV39_PAGE_SIZE_2M
#define ARCH_MMU_READ RISCV_SV39_READ
#define ARCH_MMU_STATUS_CONFLICT RISCV_SV39_STATUS_CONFLICT
#define ARCH_MMU_STATUS_INVALID RISCV_SV39_STATUS_INVALID
#define ARCH_MMU_STATUS_NEED_TABLES RISCV_SV39_STATUS_NEED_TABLES
#define ARCH_MMU_STATUS_NOT_MAPPED RISCV_SV39_STATUS_NOT_MAPPED
#define ARCH_MMU_STATUS_NO_MEMORY RISCV_SV39_STATUS_NO_MEMORY
#define ARCH_MMU_STATUS_OK RISCV_SV39_STATUS_OK
#define ARCH_MMU_STATUS_STATE RISCV_SV39_STATUS_STATE
#define ARCH_MMU_USER RISCV_SV39_USER
#define ARCH_MMU_USER_LIMIT RISCV_SV39_USER_LIMIT
#define ARCH_MMU_USER_SPACE_EMPTY RISCV_SV39_USER_SPACE_EMPTY
#define ARCH_MMU_USER_SPACE_LIVE RISCV_SV39_USER_SPACE_LIVE
#define ARCH_MMU_WRITE RISCV_SV39_WRITE
static inline void arch_mmu_sync_instructions(void)
{ riscv_mmu_sync_instructions(); }
static inline void arch_mmu_flush_address(uint64_t address)
{ riscv_mmu_flush_address(address); }
static inline void arch_mmu_flush_all(void) { riscv_mmu_flush_all(); }
/* Svvptc covers invalid-to-valid PTE publication, including non-leaf entries.
 * Valid mappings and instruction contents still need their explicit sync. */
static inline int arch_mmu_new_translation_needs_sync(void)
{ return !riscv_mmu_svvptc; }
static inline void arch_mmu_sync_instruction_cpus(uint32_t targets)
{
#if BOAROS_MAX_CPUS > 1
    riscv_smp_sync_instructions(targets);
#else
    if (targets & ~UINT32_C(1)) __builtin_trap();
    riscv_mmu_instruction_publish_barrier();
    riscv_mmu_sync_instructions();
#endif
}
static inline void arch_mmu_sync_user(uint32_t targets, uint64_t address,
    uint64_t size, int instructions)
{
#if BOAROS_MAX_CPUS > 1
    riscv_smp_sync_user(targets, address, size, instructions);
#else
    if (targets & ~UINT32_C(1)) __builtin_trap();
    if (size == BOAROS_PAGE_SIZE) riscv_mmu_flush_address(address);
    else riscv_mmu_flush_all();
    if (instructions) riscv_mmu_sync_instructions();
#endif
}
#endif

#if !defined(BOAROS_ARCH_AARCH64)
static inline void arch_mmu_sync_user_space(const struct arch_mmu_user_space *space,
    uint32_t targets, uint64_t address, uint64_t size, int instructions)
{
    (void)space;
    arch_mmu_sync_user(targets, address, size, instructions);
}

static inline void arch_mmu_publish_new_entries(const struct arch_mmu_user_space *space,
    uint64_t address, uint64_t size)
{
    arch_mmu_sync_user_space(space, 0, address, size, 0);
}

static inline void arch_mmu_flush_space_address(const struct arch_mmu_user_space *space, uint64_t address)
{
    (void)space;
    arch_mmu_flush_address(address);
}

static inline void arch_mmu_flush_space_all(const struct arch_mmu_user_space *space)
{
    (void)space;
    arch_mmu_flush_all();
}

/* Other current backends publish kernel-written instructions through their
 * instruction fence. AArch64 also needs the writer's data-cache alias. */
static inline void arch_mmu_clean_user_code_alias(const void *alias, size_t size)
{
    (void)alias;
    (void)size;
}

static inline enum arch_mmu_status arch_mmu_user_cow_replace_prepared_at(
    struct arch_mmu_user_space *space, uint64_t address, uint64_t *slot, uint64_t cookie,
    uint64_t replacement, uint32_t permissions, struct kernel_mm_retirement *retired)
{
    (void)address;
    return arch_mmu_user_cow_replace_prepared(space, slot, cookie, replacement, permissions, retired);
}
#endif

static inline uint64_t arch_mmu_untag_address(uint64_t address)
{
#if defined(BOAROS_ARCH_AARCH64)
    return aarch64_untag_address(address);
#else
    return address;
#endif
}

static inline void arch_zero_owned_memory(void *pointer, size_t bytes)
{
#if defined(__riscv)
    if (riscv_mmu_cboz64 && bytes >= 128) {
        unsigned char *block = pointer;
        size_t leading = -(uintptr_t)block & 63U;
        if (leading) {
            memset(block, 0, leading);
            block += leading;
            bytes -= leading;
        }
        for (; bytes >= 64; block += 64, bytes -= 64)
            __asm__ volatile(".insn i 0x0f, 2, zero, %0, 4" :: "r"(block) : "memory");
        pointer = block;
    }
#endif
    if (bytes) memset(pointer, 0, bytes);
}
#endif
