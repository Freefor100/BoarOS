#ifndef BOAROS_AARCH64_UACCESS_H
#define BOAROS_AARCH64_UACCESS_H

#include <stddef.h>
#include <stdint.h>

struct aarch64_uaccess_result { size_t remaining; uintptr_t cause; };

struct aarch64_uaccess_result aarch64_copy_to_user(void *, const void *, size_t);
struct aarch64_uaccess_result aarch64_copy_from_user(void *, const void *, size_t);
/* A successful string keeps the terminating NUL in remaining. */
struct aarch64_uaccess_result aarch64_copy_string_from_user(char *, const char *, size_t);

static inline int aarch64_uaccess_fault_retryable(uintptr_t syndrome)
{
    /* Translation, access flag or permission fault. The common resolver
     * checks current permissions and handles copy-on-write. */
    unsigned status = syndrome & 0x3fU;
    return status >= 4U && status <= 15U;
}

#endif
