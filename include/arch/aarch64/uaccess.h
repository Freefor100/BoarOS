#ifndef BOAROS_AARCH64_UACCESS_H
#define BOAROS_AARCH64_UACCESS_H

#include <stddef.h>
#include <stdint.h>
#include <arch/aarch64/mte.h>

struct aarch64_uaccess_result { size_t remaining; uintptr_t cause; };

struct aarch64_uaccess_result aarch64_copy_to_user(void *, const void *, size_t);
struct aarch64_uaccess_result aarch64_copy_from_user(void *, const void *, size_t);
/* Acquire-load one aligned local user word. Returns zero on a recovered fault. */
int aarch64_try_load_user_u32(const uint32_t *, uint32_t *);
/* A successful string keeps the terminating NUL in remaining. */
struct aarch64_uaccess_result aarch64_copy_string_from_user(char *, const char *, size_t);

static inline void aarch64_restore_uaccess_tco(int restore)
{
    if (restore) __asm__ volatile(".arch_extension memtag\n\tmsr tco, #1" ::: "memory");
}

static inline struct aarch64_uaccess_result aarch64_checked_copy_to_user(void *out, const void *in, size_t size)
{
    int restore = aarch64_mte_storage_active() && aarch64_mte_user_access_begin(1);
    struct aarch64_uaccess_result result = aarch64_copy_to_user(out, in, size);
    aarch64_restore_uaccess_tco(restore);
    return result;
}

static inline struct aarch64_uaccess_result aarch64_checked_copy_from_user(void *out, const void *in, size_t size)
{
    int restore = aarch64_mte_storage_active() && aarch64_mte_user_access_begin(0);
    struct aarch64_uaccess_result result = aarch64_copy_from_user(out, in, size);
    aarch64_restore_uaccess_tco(restore);
    return result;
}

static inline struct aarch64_uaccess_result aarch64_checked_copy_string_from_user(char *out, const char *in, size_t size)
{
    int restore = aarch64_mte_storage_active() && aarch64_mte_user_access_begin(0);
    struct aarch64_uaccess_result result = aarch64_copy_string_from_user(out, in, size);
    aarch64_restore_uaccess_tco(restore);
    return result;
}

static inline int aarch64_uaccess_fault_retryable(uintptr_t syndrome)
{
    /* Translation, access flag or permission fault. The common resolver
     * checks current permissions and handles copy-on-write. */
    unsigned status = syndrome & 0x3fU;
    return status >= 4U && status <= 15U;
}

#endif
