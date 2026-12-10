#ifndef BOAROS_RISCV_UACCESS_H
#define BOAROS_RISCV_UACCESS_H
#include <stddef.h>
#include <stdint.h>
struct riscv_trap_frame;
struct riscv_uaccess_result { size_t remaining; uintptr_t cause; };
struct riscv_uaccess_result riscv_copy_to_user(void *,const void *,size_t);
struct riscv_uaccess_result riscv_copy_from_user(void *,const void *,size_t);
/* Acquire-load one aligned local user word. Returns zero on a recovered fault. */
int riscv_try_load_user_u32(const uint32_t *, uint32_t *);
size_t riscv_try_user_store_load_u64(uint64_t *, uint64_t, uint64_t *);
int riscv_try_copy_sized16_to_user(void *, uint32_t *, const void *);
/* Copy one full page between distinct, page-aligned kernel mappings. */
void riscv_copy_page(void *,const void *);
/* A successful string keeps the terminating NUL in remaining. */
struct riscv_uaccess_result riscv_copy_string_from_user(char *,const char *,size_t);
int riscv_uaccess_fault(struct riscv_trap_frame *);

static inline int riscv_uaccess_fault_retryable(uintptr_t cause)
{
    return cause == 13 || cause == 15; /* Load or store page fault. */
}
#endif
