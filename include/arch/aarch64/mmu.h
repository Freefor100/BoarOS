#ifndef BOAROS_ARCH_AARCH64_MMU_H
#define BOAROS_ARCH_AARCH64_MMU_H

#include <kernel/page.h>
#include <stddef.h>
#include <stdint.h>

struct dtb_boot_info;
struct kernel_mm_leaf;
struct physical_page_allocator;

#define AARCH64_VA_BITS 39U
#define AARCH64_USER_TOP (UINT64_C(1) << AARCH64_VA_BITS)
#define AARCH64_DIRECT_BASE (~(AARCH64_USER_TOP - 1U))

static inline void *aarch64_direct_pointer(uint64_t physical)
{ return (void *)(uintptr_t)(AARCH64_DIRECT_BASE | physical); }

static inline uint64_t aarch64_direct_physical(const void *alias)
{ return (uintptr_t)alias - AARCH64_DIRECT_BASE; }
#define ARCH_MMU_PAGE_SIZE BOAROS_PAGE_SIZE
#define ARCH_MMU_USER_LIMIT AARCH64_USER_TOP
#define ARCH_MMU_READ 1U
#define ARCH_MMU_WRITE 2U
#define ARCH_MMU_EXECUTE 4U
#define ARCH_MMU_USER 8U

enum arch_mmu_status {
    ARCH_MMU_STATUS_OK,
    ARCH_MMU_STATUS_INVALID,
    ARCH_MMU_STATUS_NO_MEMORY,
    ARCH_MMU_STATUS_CONFLICT,
    ARCH_MMU_STATUS_STATE,
    ARCH_MMU_STATUS_NOT_MAPPED,
};

struct arch_mmu_user_space {
    struct physical_page_allocator *allocator;
    uint64_t root_address;
};

int aarch64_boot_mmu_enable(struct physical_page_allocator *,
                            const struct dtb_boot_info *, const uintptr_t *, size_t);
int aarch64_user_space_create(struct physical_page_allocator *, struct arch_mmu_user_space *);
enum arch_mmu_status arch_mmu_user_space_destroy(struct arch_mmu_user_space *);

/* A successful map consumes one base-page owner. A snapshot is a borrow.
 * Callers serialize changes and synchronize new executable contents before
 * allowing EL0 to fetch them. */
enum arch_mmu_status arch_mmu_user_map_owned_page(
    struct arch_mmu_user_space *, uint64_t address, uint64_t physical, uint32_t permissions);
enum arch_mmu_status arch_mmu_user_map_zeroed_page(
    struct arch_mmu_user_space *, uint64_t address, uint32_t permissions);
enum arch_mmu_status arch_mmu_user_leaf_snapshot(
    const struct arch_mmu_user_space *, uint64_t address, struct kernel_mm_leaf *);
/* Zero permissions retain ownership behind a faulting descriptor. Unmap
 * invalidates the translation before releasing the leaf. Intermediate
 * tables remain owned by the address space until destruction. */
enum arch_mmu_status arch_mmu_user_protect_resident_page(
    struct arch_mmu_user_space *, uint64_t address, uint32_t permissions);
enum arch_mmu_status aarch64_user_page_unmap(struct arch_mmu_user_space *, uint64_t address);
uint64_t arch_mmu_current_context(void);
enum arch_mmu_status arch_mmu_switch_context(uint64_t root);
void aarch64_user_sync_code(void *, size_t);

#endif
