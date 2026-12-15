#ifndef BOAROS_KERNEL_UACCESS_H
#define BOAROS_KERNEL_UACCESS_H

#include <stddef.h>
#include <stdint.h>

struct kernel_mm;

#if defined(BOAROS_ARCH_AARCH64)
uint64_t aarch64_user_access_tagged_address(uint64_t address);
uint64_t aarch64_user_buffer_tagged_address(uint64_t address);
#endif

/* Use on addresses the kernel will dereference, not mapping destinations
 * or scalar values that merely share a syscall argument slot with pointers. */
static inline uint64_t kernel_user_access_address(uint64_t address)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (__builtin_expect(address >> 56, 0)) return aarch64_user_access_tagged_address(address);
#endif
    return address;
}

/* User buffer snapshots can retain the logical tag for checked native
 * accesses. Address arithmetic for software page lookup uses the helper above. */
static inline uint64_t kernel_user_buffer_address(uint64_t address)
{
#if defined(BOAROS_ARCH_AARCH64)
    if (__builtin_expect(address >> 56, 0)) return aarch64_user_buffer_tagged_address(address);
#endif
    return address;
}

enum kernel_uaccess_status {
    KERNEL_UACCESS_STATUS_OK = 0,
    KERNEL_UACCESS_STATUS_INVALID_ARGUMENT,
    KERNEL_UACCESS_STATUS_FAULT,
    KERNEL_UACCESS_STATUS_TOO_LONG,
    KERNEL_UACCESS_STATUS_STATE,
};

enum kernel_uaccess_status kernel_user_range_check(
    uint64_t user_address,
    size_t size);

/* 调用者持有MM owner；每个基页片段经权限检查取得实际pin后复制，
 * fault及最后pin之间的映射/临时写许可变化须重查，失败报告精确已复制前缀。
 * pin只保证物理存活；受控磁盘页写借用覆盖复制到归还，快照须排空该页写者。
 * 默认业务仍限CPU0；受控域以MM gate/raw、活动集合和确认失效后回收保护并发。
 * 不能以pin代替内容同步，或把此接口解释为普通用户/所有文件业务的SMP支持。 */
enum kernel_uaccess_status kernel_copy_to_user(
    struct kernel_mm *mm,
    uint64_t user_destination,
    const void *kernel_source,
    size_t size,
    size_t *bytes_copied);

/* Two consecutive 64-bit fields, in order. A fault at the second word
 * preserves the first one. */
#if defined(__loongarch__)
enum kernel_uaccess_status kernel_put_user_pair(struct kernel_mm *, uint64_t address,
    uint64_t first, uint64_t second);
#else
static inline enum kernel_uaccess_status kernel_put_user_pair(struct kernel_mm *mm,
    uint64_t address, uint64_t first, uint64_t second)
{
    uint64_t pair[] = {first, second};
    size_t copied;
    enum kernel_uaccess_status status = kernel_copy_to_user(mm, address, pair, sizeof(pair), &copied);
    return !status && copied != sizeof(pair) ? KERNEL_UACCESS_STATUS_STATE : status;
}
#endif

enum kernel_uaccess_status kernel_copy_from_user(
    struct kernel_mm *mm,
    void *kernel_destination,
    uint64_t user_source,
    size_t size,
    size_t *bytes_copied);

/* Copy from an active local address space without resolving faults. Returns
 * the copied prefix, or zero if native access is unavailable. */
size_t kernel_copy_from_user_nofault(struct kernel_mm *, void *,
    uint64_t user_source, size_t size);
size_t kernel_copy_to_user_nofault(struct kernel_mm *, uint64_t user_destination,
    const void *, size_t size);

#if defined(__riscv)
/* Store the first word and read the second at a 16-byte aligned address.
 * Return the completed byte count. Only 16 bytes update the read output. */
size_t kernel_try_user_store_load_u64(struct kernel_mm *, uint64_t address,
    uint64_t value, uint64_t *loaded);

/* An aligned 16-byte output with a separate 32-bit length on the same user
 * page. Return 0 for the caller's normal size handling and fault recovery. */
int kernel_try_copy_sized16_to_user(struct kernel_mm *, uint64_t destination,
    uint64_t length, const void *source);
#endif

/* Check structure bytes after the known prefix. Return E2BIG for a nonzero
 * byte and EFAULT for inaccessible memory. Check each page before the next. */
int kernel_user_check_zero_tail(struct kernel_mm *, uint64_t address,
    size_t known, size_t size);

/* write/COW解析完成后，对实际pin的对齐32位字执行原生原子比较交换。
 * pin负责页存活；futex键、比较与等待登记的同步由futex桶操作负责。 */
enum kernel_uaccess_status kernel_user_cmpxchg_u32(
    struct kernel_mm *mm, uint64_t user_address,
    uint32_t expected, uint32_t desired, uint32_t *observed);

/* On success, string_length excludes the terminating NUL byte. */
enum kernel_uaccess_status kernel_copy_string_from_user(
    struct kernel_mm *mm,
    char *kernel_destination,
    uint64_t user_source,
    size_t capacity,
    size_t *string_length);

#endif
