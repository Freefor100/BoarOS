#ifndef BOAROS_ARCH_LOONGARCH_UACCESS_H
#define BOAROS_ARCH_LOONGARCH_UACCESS_H

#include <stddef.h>
#include <stdint.h>

struct arch_trap_frame;
struct kernel_mm;
struct la_uaccess_result { size_t remaining; uintptr_t cause; };

struct la_uaccess_result la_put_user_pair(void *, uint64_t, uint64_t);
struct la_uaccess_result la_copy_to_user(void *, const void *, size_t);
struct la_uaccess_result la_copy_from_user(void *, const void *, size_t);
/* A successful string keeps the terminating NUL in remaining. */
struct la_uaccess_result la_copy_string_from_user(char *, const char *, size_t);

int la_try_load_user_u32(const uint32_t *, uint32_t *);
/* Return the unsigned byte, or -1 when the normal fault path is needed. */
int la_try_load_user_byte(const unsigned char *);
int la_user_byte_nofault(const struct kernel_mm *, uint64_t);
int la_uaccess_fault(struct arch_trap_frame *);

static inline int la_uaccess_fault_retryable(uintptr_t cause)
{
    /* PIL (1), PIS (2), PME (4), PNR (5), PPI (7). */
    return cause == 1U || cause == 2U || cause == 4U || cause == 5U || cause == 7U;
}

#endif
