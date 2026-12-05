#ifndef BOAROS_ARCH_AARCH64_MTE_H
#define BOAROS_ARCH_AARCH64_MTE_H

#include <stdint.h>

struct physical_page_allocator;

int aarch64_cpu_has_mte_storage(void);
extern unsigned aarch64_mte_ram_enabled;
static inline int aarch64_mte_storage_active(void)
{ return aarch64_mte_ram_enabled != 0; }
void aarch64_mte_clear_tags(uint64_t physical, uint64_t size);
void aarch64_mte_copy_tags(uint64_t destination, uint64_t source, uint64_t size);

/* Callers hold live allocation owners. Preparation preserves an existing
 * tag store. A copy target has never been visible through a user leaf. */
void aarch64_physical_prepare_mte_tags(struct physical_page_allocator *, uint64_t physical, unsigned order);
int aarch64_physical_copy_mte_tags(struct physical_page_allocator *, uint64_t destination,
                                   uint64_t source, unsigned order);

#endif
