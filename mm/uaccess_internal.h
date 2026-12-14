#ifndef BOAROS_MM_UACCESS_INTERNAL_H
#define BOAROS_MM_UACCESS_INTERNAL_H

#include <kernel/mm.h>
#include <kernel/uaccess.h>
#include <kernel/cost.h>
#include <arch/uaccess.h>

#if ARCH_UACCESS_NATIVE
/* The caller validated the whole numerical range and owns the local raw
 * scope. These copies still use the architecture's user-access checks. */
size_t kernel_copy_from_user_nofault_locked(struct kernel_mm *,void *,uint64_t,size_t);
size_t kernel_copy_to_user_nofault_locked(struct kernel_mm *,uint64_t,const void *,size_t);
#endif

#if BOAROS_MAX_CPUS == 1
/* Caller keeps interrupts disabled through a bounded, nonblocking copy.
 * The page-table entry owns the bytes. Copies within the same physical page
 * use its kernel address so memmove can recognize overlap. */
#if defined(__loongarch__)
void *kernel_mm_ready_user_address(const struct kernel_mm *, uint64_t address,
    uint32_t access, uint64_t cache_page);
#else
void *kernel_mm_ready_user_address(const struct kernel_mm *, uint64_t address, uint32_t access);
#endif
static inline void *kernel_mm_ready_cache_address(const struct kernel_mm *mm, uint64_t address,
    uint32_t access, uint64_t cache_page)
{
#if defined(__loongarch__)
    return kernel_mm_ready_user_address(mm, address, access, cache_page);
#else
    (void)cache_page;
    return kernel_mm_ready_user_address(mm, address, access);
#endif
}
#endif

/* Success transfers one base-page reference. Other mappings use the
 * ordinary fault and pin path, including its compound-page ownership. */
void *kernel_mm_retain_ready_read_page(const struct kernel_mm *, uint64_t address);

int kernel_mm_local_secret_address(struct kernel_mm *,uint64_t address);

#if defined(__loongarch__) || (BOAROS_MAX_CPUS > 1 && ARCH_UACCESS_NATIVE)
struct kernel_raw_read_guard;
/* The returned base-page window ends with the caller's read guard. */
unsigned char *kernel_mm_borrow_ready_user(struct kernel_mm *,uint64_t address,bool write,
    struct kernel_raw_read_guard *);
#endif
#if defined(__loongarch__)
enum kernel_user_copy_direction { USER_COPY_IN, USER_COPY_OUT, USER_COPY_STRING };
#define KERNEL_MM_SHORT_COPY_BYTES 256U
#define KERNEL_MM_READY_COPY_BYTES 4096U
/* One validated base page, with a bounded copy under page-table read protection. */
int kernel_mm_copy_ready_short(struct kernel_mm *,uint64_t address,void *buffer,
    size_t length,enum kernel_user_copy_direction,size_t *copied);
enum kernel_mm_status kernel_mm_copy_local_secret(struct kernel_mm *,uint64_t address,
    void *buffer,size_t length,enum kernel_user_copy_direction,size_t *copied);
#endif

/* Share fault/retry preparation while allowing GUP-style callers to retain
 * ENOMEM. Ordinary copy callers still translate a failed pin to EFAULT. */
static inline enum kernel_mm_status kernel_uaccess_pin_resolved(
    struct kernel_mm *mm,uint64_t address,uint64_t second,uint32_t access,
    struct kernel_mm_user_pin *pin,unsigned *count)
{
    COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);
    enum kernel_mm_status status=count ? kernel_mm_pin_user_pair(mm,address,second,access,pin,count) :
        kernel_mm_pin_user_page(mm,address,access,pin);
    if (status==KERNEL_MM_STATUS_NOT_MAPPED || status==KERNEL_MM_STATUS_ACCESS) {
        status=kernel_mm_resolve_user_pin(mm,address,access,pin);
        if (!status && count) {
            *count=1;
            enum kernel_mm_status next=kernel_mm_try_pin_user_page(mm,second,access,pin+1);
            if (!next) *count=2;
            else if (next!=KERNEL_MM_STATUS_NOT_MAPPED && next!=KERNEL_MM_STATUS_ACCESS &&
                next!=KERNEL_MM_STATUS_ADDRESS_SPACE && next!=KERNEL_MM_STATUS_CONFLICT) __builtin_trap();
        }
    }
    if(!status && count){COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);}
    return status;
}

/* 实际复制方持有MM owner；成功返回的物理pin由同一调用现场归还。
 * fault可睡眠，调用前不得持有目标inode I/O或缓存写入借用。 */
enum kernel_uaccess_status kernel_uaccess_pin_user_page(
    struct kernel_mm *, uint64_t address, uint32_t access,
    struct kernel_mm_user_pin *);
enum kernel_uaccess_status kernel_uaccess_pin_user_pair(
    struct kernel_mm *, uint64_t first,uint64_t second,uint32_t access,
    struct kernel_mm_user_pin pins[2],unsigned *count);

/* 同一批已取得的数据片段共用当前用户页；换页前先归还，fault不持旧pin。
 * cursor不可复制，调用者必须在下一次存储等待和退出前finish。 */
struct kernel_uaccess_write_cursor {
    struct kernel_mm_user_pin pin;
    uint64_t virtual_page;
};
enum kernel_uaccess_status kernel_uaccess_write_cursor_copy(
    struct kernel_mm *, struct kernel_uaccess_write_cursor *,
    uint64_t destination, const void *source, size_t size, size_t *copied);
void kernel_uaccess_write_cursor_finish(struct kernel_uaccess_write_cursor *);


#endif
