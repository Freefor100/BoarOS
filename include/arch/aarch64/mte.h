#ifndef BOAROS_ARCH_AARCH64_MTE_H
#define BOAROS_ARCH_AARCH64_MTE_H

#include <stddef.h>
#include <stdint.h>

struct physical_page_allocator;
struct kernel_task;

#define AARCH64_PSTATE_TCO (UINT64_C(1) << 25)
#define AARCH64_MTE_GRANULE 16U
#define AARCH64_MTE_TAGS_PER_PAGE (4096U / AARCH64_MTE_GRANULE)
#define AARCH64_MTE_PACKED_PAGE (AARCH64_MTE_TAGS_PER_PAGE / 2)
#define AARCH64_PT_MEMTAG_MTE UINT32_C(0x70000002)

enum { AARCH64_PTRACE_PEEKMTETAGS = 33, AARCH64_PTRACE_POKEMTETAGS = 34 };
enum aarch64_mte_mode {
    AARCH64_MTE_IGNORE, AARCH64_MTE_SYNC, AARCH64_MTE_ASYNC, AARCH64_MTE_ASYMM,
};

int aarch64_cpu_has_mte_storage(void);
unsigned aarch64_user_mte_level(void);
extern unsigned aarch64_mte_ram_enabled;
static inline int aarch64_mte_storage_active(void)
{ return aarch64_mte_ram_enabled != 0; }
void aarch64_mte_clear_tags(uint64_t physical, uint64_t size);
void aarch64_mte_copy_tags(uint64_t destination, uint64_t source, uint64_t size);
void aarch64_mte_transfer_tags(void *address, unsigned char *tags, size_t count, int writing);
int aarch64_mte_pack_page(const void *address, uint64_t *tags);
int aarch64_mte_ptrace(struct kernel_task *caller, struct kernel_task *target,
                      uint64_t address, uint64_t iovec, int writing);
void aarch64_mte_initialize_user_cpu(void);
enum aarch64_mte_mode aarch64_mte_preferred_mode(unsigned cpu);
int aarch64_mte_set_preferred_mode(unsigned cpu, enum aarch64_mte_mode mode);
void aarch64_mte_install_user_control(unsigned control);
void aarch64_mte_capture_user_fault(struct kernel_task *);
int aarch64_mte_user_access_begin(int writing);

/* Callers hold live allocation owners. Preparation preserves an existing
 * tag store. A copy target has never been visible through a user leaf. */
void aarch64_physical_prepare_mte_tags(struct physical_page_allocator *, uint64_t physical, unsigned order);
int aarch64_physical_mte_tags_ready(struct physical_page_allocator *, uint64_t physical, unsigned order);
int aarch64_physical_copy_mte_tags(struct physical_page_allocator *, uint64_t destination,
                                   uint64_t source, unsigned order);

#endif
