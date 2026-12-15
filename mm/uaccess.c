#include <kernel/cost.h>
#include <kernel/cpu.h>
#include <kernel/errno.h>
#include <arch/mmu.h>
#include <arch/uaccess.h>
#include <kernel/task.h>
#if ARCH_UACCESS_NATIVE
#include <kernel/task_state.h>
#endif
#include <kernel/scheduler.h>
#include <kernel/mm.h>
#include <kernel/page.h>
#include <kernel/physical_page.h>
#include <kernel/uaccess.h>
#include "uaccess_internal.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static inline enum kernel_uaccess_status user_range_check(
    uint64_t user_address,
    size_t size)
{
    /* 这里只做区间算术；实际权限由本核硬件访问或远端MM pin检查。 */
    if (size == 0U) {
        return KERNEL_UACCESS_STATUS_OK;
    }
    if (user_address >= ARCH_MMU_USER_LIMIT ||
        (uint64_t)size > ARCH_MMU_USER_LIMIT - user_address) {
        return KERNEL_UACCESS_STATUS_FAULT;
    }
    return KERNEL_UACCESS_STATUS_OK;
}

enum kernel_uaccess_status kernel_user_range_check(uint64_t address, size_t size)
{
    enum kernel_uaccess_status status = user_range_check(address, size);
#if defined(BOAROS_ARCH_AARCH64)
    if (__builtin_expect(status == KERNEL_UACCESS_STATUS_FAULT, 0))
        return user_range_check(kernel_user_access_address(address), size);
#endif
    return status;
}

static inline enum kernel_uaccess_status access_status(enum kernel_mm_status status)
{
    if (status==KERNEL_MM_STATUS_OK) return KERNEL_UACCESS_STATUS_OK;
    if (status==KERNEL_MM_STATUS_NOT_MAPPED || status==KERNEL_MM_STATUS_ACCESS ||
        status==KERNEL_MM_STATUS_ADDRESS_SPACE || status==KERNEL_MM_STATUS_BUS_FAULT ||
        status==KERNEL_MM_STATUS_NO_MEMORY) return KERNEL_UACCESS_STATUS_FAULT;
    return KERNEL_UACCESS_STATUS_STATE;
}

/* The same fault/retry rule applies to a single page and a bounded prefix.
 * Only the first page may fault; a second page is borrowed if already ready. */
static inline enum kernel_uaccess_status pin_user_prefix(
    struct kernel_mm *mm,uint64_t address,uint64_t second,uint32_t access,
    struct kernel_mm_user_pin *pin,unsigned *count)
{
    return access_status(kernel_uaccess_pin_resolved(mm, address, second, access, pin, count));
}

#if defined(__loongarch__)
static inline int copy_ready_short(struct kernel_mm *mm,uint64_t address,void *buffer,
    size_t length,enum kernel_user_copy_direction direction,size_t *copied)
{
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag=kernel_cost_capture();
    uint64_t start=kernel_cost_clock();
#endif
    int ready=kernel_mm_copy_ready_short(mm,address,buffer,length,direction,copied);
    if (ready) {
        COST_ADD(USER_RESOLUTIONS,1);COST_IO_ADD(4,1);
#if BOAROS_COST_DIAGNOSTICS
        size_t bytes=*copied+(direction==USER_COPY_STRING && *copied<length);
        kernel_cost_add_tag(tag,COST_UACCESS_COPY_TICKS,kernel_cost_clock()-start);
        kernel_cost_add_tag(tag,COST_UACCESS_COPY_BYTES,bytes);
#endif
    }
    return ready;
}
#endif

#if ARCH_UACCESS_NATIVE
static inline int local_user_mm(const struct kernel_mm *mm)
{
    const struct kernel_cpu *cpu = kernel_cpu_current();
    const struct kernel_task *task = cpu->current;
    return mm && mm->state == KERNEL_MM_LIVE && mm->record &&
        cpu->active_mm_record == mm->record && task &&
        task->arch.user_mode == 1U &&
        task->state == KERNEL_THREAD_STATE_RUNNING &&
        (!BOAROS_LOCK_DEBUG || kernel_task_has_user_context(task));
}

static enum kernel_uaccess_status resolve_copy_fault(struct kernel_mm *mm,
    uint64_t address,uint32_t access,uintptr_t cause)
{
    if (!arch_uaccess_fault_retryable(cause)) return KERNEL_UACCESS_STATUS_FAULT;
    return access_status(kernel_mm_resolve_user_fault(mm,kernel_user_access_address(address),access));
}

static __attribute__((noinline)) enum kernel_uaccess_status local_copy_slow(
    struct kernel_mm *mm, uint64_t user, void *buffer, size_t size,
    size_t *copied, int writing, struct arch_uaccess_result result)
{
    size_t remaining = size;
    for (;;) {
        if (result.remaining > remaining) __builtin_trap();
        size_t done = remaining - result.remaining;
        if (writing) COST_ADD(COPY_TO_USER, done);
        else { COST_ADD(COPY_FROM_USER, done); COST_IO_ADD(3, done); }
        *copied += done;
        if (!result.remaining) return KERNEL_UACCESS_STATUS_OK;
        /* The hardware fault already returned through its recovery PC. No
         * nested trap frame remains while the common resolver may sleep. */
        enum kernel_uaccess_status status = resolve_copy_fault(mm, user + *copied,
            writing ? KERNEL_MM_WRITE : KERNEL_MM_READ, result.cause);
        if (status) return status;
        if (*copied >= size) return KERNEL_UACCESS_STATUS_OK;
        remaining = size - *copied;
#if BOAROS_COST_DIAGNOSTICS
        struct kernel_cost_tag tag = kernel_cost_capture();
        uint64_t start = kernel_cost_clock();
#endif
        result = writing ?
            arch_copy_to_user((void *)(uintptr_t)(user + *copied), (char *)buffer + *copied, remaining) :
            arch_copy_from_user((char *)buffer + *copied, (void *)(uintptr_t)(user + *copied), remaining);
#if BOAROS_COST_DIAGNOSTICS
        size_t step = result.remaining <= remaining ? remaining - result.remaining : 0;
        kernel_cost_add_tag(tag, COST_UACCESS_COPY_TICKS, kernel_cost_clock() - start);
        kernel_cost_add_tag(tag, COST_UACCESS_COPY_BYTES, step);
#endif
    }
}

static inline enum kernel_uaccess_status local_copy(struct kernel_mm *mm, uint64_t user,
    void *buffer, size_t size, size_t *copied, int writing)
{
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag = kernel_cost_capture();
    uint64_t start = kernel_cost_clock();
#endif
    struct arch_uaccess_result result = writing ?
        arch_copy_to_user((void *)(uintptr_t)user, buffer, size) :
        arch_copy_from_user(buffer, (void *)(uintptr_t)user, size);
#if BOAROS_COST_DIAGNOSTICS
    size_t step = result.remaining <= size ? size - result.remaining : 0;
    kernel_cost_add_tag(tag, COST_UACCESS_COPY_TICKS, kernel_cost_clock() - start);
    kernel_cost_add_tag(tag, COST_UACCESS_COPY_BYTES, step);
#endif
    if (__builtin_expect(result.remaining == 0U, 1)) {
        if (writing) COST_ADD(COPY_TO_USER, size);
        else { COST_ADD(COPY_FROM_USER, size); COST_IO_ADD(3, size); }
        *copied = size;
        return KERNEL_UACCESS_STATUS_OK;
    }
    *copied = 0U;
    return local_copy_slow(mm, user, buffer, size, copied, writing, result);
}

static __attribute__((noinline)) enum kernel_uaccess_status local_string_slow(
    struct kernel_mm *mm, char *buffer, uint64_t user, size_t capacity,
    size_t *length, size_t copied, size_t count, struct arch_uaccess_result result)
{
    uint64_t canonical = kernel_user_access_address(user);
    for (;;) {
        if (result.remaining > count) __builtin_trap();
        copied += count - result.remaining;
        *length = copied;
        if (!result.cause) {
            return result.remaining ? KERNEL_UACCESS_STATUS_OK :
                copied == capacity ? KERNEL_UACCESS_STATUS_TOO_LONG : KERNEL_UACCESS_STATUS_FAULT;
        }
        enum kernel_uaccess_status status = resolve_copy_fault(mm, user + copied,
            KERNEL_MM_READ, result.cause);
        if (status) return status;
        if (copied >= capacity) break;
        uint64_t current = canonical + copied;
        if (current >= ARCH_MMU_USER_LIMIT) break;
        count = capacity - copied;
        if (count > ARCH_MMU_USER_LIMIT - current) count = ARCH_MMU_USER_LIMIT - current;
        result = arch_copy_string_from_user(buffer + copied,
            (const char *)(uintptr_t)(user + copied), count);
    }
    *length = copied;
    return KERNEL_UACCESS_STATUS_FAULT;
}

static inline enum kernel_uaccess_status local_string(struct kernel_mm *mm, char *buffer,
    uint64_t user, size_t capacity, size_t *length)
{
    uint64_t canonical = kernel_user_access_address(user);
    if (__builtin_expect(canonical >= ARCH_MMU_USER_LIMIT, 0)) {
        *length = 0U;
        return KERNEL_UACCESS_STATUS_FAULT;
    }
    size_t count = capacity;
    if (__builtin_expect(count > ARCH_MMU_USER_LIMIT - canonical, 0))
        count = ARCH_MMU_USER_LIMIT - canonical;
    struct arch_uaccess_result result = arch_copy_string_from_user(buffer,
        (const char *)(uintptr_t)user, count);
    if (__builtin_expect(!result.cause && result.remaining && result.remaining <= count, 1)) {
        *length = count - result.remaining;
        return KERNEL_UACCESS_STATUS_OK;
    }
    return local_string_slow(mm, buffer, user, capacity, length, 0U, count, result);
}
#endif

#if defined(__riscv)
size_t kernel_try_user_store_load_u64(struct kernel_mm *mm, uint64_t address,
    uint64_t value, uint64_t *loaded)
{
    if ((address & 15U) || user_range_check(address,16) || !local_user_mm(mm)) return 0;
    COST_SCOPE(copy, UACCESS_COPY_TICKS);
    size_t copied = riscv_try_user_store_load_u64((uint64_t *)(uintptr_t)address, value, loaded);
    COST_ADD(UACCESS_COPY_BYTES,copied);
    if (copied) COST_ADD(COPY_TO_USER,8);
    if (copied==16) { COST_ADD(COPY_FROM_USER,8); COST_IO_ADD(3,8); }
    return copied;
}

int kernel_try_copy_sized16_to_user(struct kernel_mm *mm, uint64_t destination,
    uint64_t length, const void *source)
{
    if ((destination | length | (uintptr_t)source) & 3U ||
        ((destination ^ length) & ~BOAROS_PAGE_MASK) ||
        (destination & BOAROS_PAGE_MASK) > BOAROS_PAGE_SIZE - 16 ||
        (destination < length ? length - destination < 16 : destination - length < 4) ||
        kernel_user_range_check(length, sizeof(uint32_t)) || !local_user_mm(mm))
        return 0;
    /* The writer accepts only an existing capacity of 16. A fault after
     * publishing the length leaves the same capacity for the normal path. */
    COST_SCOPE(copy, UACCESS_COPY_TICKS);
    int result=riscv_try_copy_sized16_to_user((void *)(uintptr_t)destination,
        (uint32_t *)(uintptr_t)length,source);
    if (result) {
        COST_ADD(UACCESS_COPY_BYTES,24);
        COST_ADD(COPY_FROM_USER,4);
        COST_IO_ADD(3,4);
        COST_ADD(COPY_TO_USER,20);
    }
    return result;
}
#endif

#if defined(__loongarch__)
int la_user_byte_nofault(const struct kernel_mm *mm, uint64_t source)
{
    if (user_range_check(source, 1) || !local_user_mm(mm)) return -1;
    int byte = la_try_load_user_byte((const unsigned char *)(uintptr_t)source);
    if (byte >= 0) { COST_ADD(COPY_FROM_USER, 1); COST_IO_ADD(3, 1); }
    return byte;
}
#endif

size_t kernel_copy_from_user_nofault(struct kernel_mm *mm, void *destination,
    uint64_t user_source, size_t size)
{
#if ARCH_UACCESS_NATIVE
    if (local_user_mm(mm) && !kernel_user_range_check(user_source,size)) {
        struct arch_uaccess_result result =
            arch_copy_from_user(destination,(const void *)(uintptr_t)user_source,size);
        if (result.remaining>size) __builtin_trap();
        size_t copied=size-result.remaining;
        COST_ADD(COPY_FROM_USER,copied);
        COST_IO_ADD(3,copied);
        return copied;
    }
#else
    (void)mm;(void)destination;(void)user_source;(void)size;
#endif
    return 0;
}

size_t kernel_copy_to_user_nofault(struct kernel_mm *mm, uint64_t destination,
    const void *source, size_t size)
{
#if ARCH_UACCESS_NATIVE
    if (local_user_mm(mm) && !kernel_user_range_check(destination,size)) {
        struct arch_uaccess_result result =
            arch_copy_to_user((void *)(uintptr_t)destination,source,size);
        if (result.remaining>size) __builtin_trap();
        size_t copied=size-result.remaining;
        COST_ADD(COPY_TO_USER,copied);
        return copied;
    }
#else
    (void)mm;(void)destination;(void)source;(void)size;
#endif
    return 0;
}

#if ARCH_UACCESS_NATIVE
static inline int local_copy_owner_locked(const struct kernel_mm *mm)
{
    const struct kernel_cpu *cpu=kernel_cpu_current();
    const struct kernel_task *task=cpu->current;
    return mm->state==KERNEL_MM_LIVE && mm->record && mm->record==cpu->active_mm_record && task &&
        arch_current_thread_get()==task && task->arch.user_mode==1U &&
        task->state==KERNEL_THREAD_STATE_RUNNING &&
        (!BOAROS_LOCK_DEBUG || kernel_task_has_user_context(task));
}

size_t kernel_copy_from_user_nofault_locked(struct kernel_mm *mm,void *destination,
    uint64_t source,size_t size)
{
    if (!local_copy_owner_locked(mm)) return 0;
    struct arch_uaccess_result result=arch_copy_from_user(destination,
        (const void *)(uintptr_t)source,size);
    return size-result.remaining;
}

size_t kernel_copy_to_user_nofault_locked(struct kernel_mm *mm,uint64_t destination,
    const void *source,size_t size)
{
    if (!local_copy_owner_locked(mm)) return 0;
    struct arch_uaccess_result result=arch_copy_to_user((void *)(uintptr_t)destination,source,size);
    return size-result.remaining;
}
#endif

enum kernel_mm_status kernel_mm_try_read_user_instruction(const struct kernel_mm *mm,
    uint64_t pc, uint32_t *instruction)
{
    if ((pc & 3U) || kernel_user_range_check(pc, sizeof(*instruction)))
        return KERNEL_MM_STATUS_NOT_MAPPED;
    struct kernel_mm_user_pin pin = {0};
    enum kernel_mm_status status = kernel_mm_try_pin_user_page(mm, pc, KERNEL_MM_EXECUTE, &pin);
    if (status) return status;
    memcpy(instruction, (unsigned char *)pin.page + (pc & BOAROS_PAGE_MASK), sizeof(*instruction));
    kernel_mm_unpin_user_page(&pin);
    return KERNEL_MM_STATUS_OK;
}

int kernel_user_check_zero_tail(struct kernel_mm *mm, uint64_t address,
    size_t known, size_t size)
{
    for (size_t offset=known; offset<size;) {
        uint64_t words[8];
        size_t count=size-offset, copied;
        if (address>UINT64_MAX-offset) return -KERNEL_EFAULT;
        uint64_t source=address+offset;
        size_t page_left=BOAROS_PAGE_SIZE-(source&BOAROS_PAGE_MASK);
        if (count>sizeof(words)) count=sizeof(words);
        if (count>page_left) count=page_left;
        if (kernel_copy_from_user(mm,words,source,count,&copied) || copied!=count)
            return -KERNEL_EFAULT;
        size_t complete_words=count/sizeof(words[0]);
        for (size_t i=0;i<complete_words;i++) if (words[i]) return -KERNEL_E2BIG;
        const unsigned char *bytes=(const unsigned char *)words;
        for (size_t i=complete_words*sizeof(words[0]);i<count;i++)
            if (bytes[i]) return -KERNEL_E2BIG;
        offset+=count;
    }
    return 0;
}

enum kernel_uaccess_status kernel_uaccess_pin_user_page(
    struct kernel_mm *mm,uint64_t address,uint32_t access,struct kernel_mm_user_pin *pin)
{ return pin_user_prefix(mm,address,0,access,pin,NULL); }

enum kernel_uaccess_status kernel_uaccess_pin_user_pair(
    struct kernel_mm *mm,uint64_t first,uint64_t second,uint32_t access,
    struct kernel_mm_user_pin pins[2],unsigned *count)
{ return pin_user_prefix(mm,first,second,access,pins,count); }


void kernel_uaccess_write_cursor_finish(struct kernel_uaccess_write_cursor *cursor)
{
    if (cursor->pin.registration) kernel_mm_unpin_user_page(&cursor->pin);
}

static inline void copy_to_pinned_page(void *destination,const void *source,size_t size)
{
#if BOAROS_COST_DIAGNOSTICS
    struct kernel_cost_tag tag=kernel_cost_capture();
    uint64_t start=kernel_cost_clock();
#endif
    memcpy(destination,source,size);
#if BOAROS_COST_DIAGNOSTICS
    kernel_cost_add_tag(tag,COST_UACCESS_COPY_TICKS,kernel_cost_clock()-start);
    kernel_cost_add_tag(tag,COST_UACCESS_COPY_BYTES,size);
#endif
    COST_ADD(COPY_TO_USER,size);
}

enum kernel_uaccess_status kernel_uaccess_write_cursor_copy(
    struct kernel_mm *mm,
    struct kernel_uaccess_write_cursor *cursor,
    uint64_t user_destination,
    const void *kernel_source,
    size_t size,
    size_t *bytes_copied)
{
    const unsigned char *source = kernel_source;
    size_t copied = 0U;

    if (mm == 0 || cursor == 0 || bytes_copied == 0 ||
        (size != 0U && kernel_source == 0)) {
        return KERNEL_UACCESS_STATUS_INVALID_ARGUMENT;
    }
    if (size == 0U) {
        *bytes_copied = 0U;
        return KERNEL_UACCESS_STATUS_OK;
    }
    uint64_t canonical = kernel_user_access_address(user_destination);
    if (user_range_check(canonical, size) !=
        KERNEL_UACCESS_STATUS_OK) {
        kernel_uaccess_write_cursor_finish(cursor);
        *bytes_copied = 0U;
        return KERNEL_UACCESS_STATUS_FAULT;
    }

#if ARCH_UACCESS_NATIVE
    if (local_user_mm(mm)) {
        kernel_uaccess_write_cursor_finish(cursor);
#if BOAROS_MAX_CPUS == 1 && defined(__riscv)
        /* Whole-page copies can alternate between two translations at the
         * same index. QEMU's direct-mapped table uses at least six index bits. */
        const uint64_t index_mask=63U*BOAROS_PAGE_SIZE;
        const uintptr_t source_address=(uintptr_t)kernel_source;
        if (size==BOAROS_PAGE_SIZE &&
            !((user_destination | source_address)&BOAROS_PAGE_MASK) &&
            !((user_destination ^ source_address)&index_mask) &&
            !kernel_mm_try_pin_user_page(mm,user_destination,KERNEL_MM_WRITE,&cursor->pin)) {
            uintptr_t mapped=(uintptr_t)cursor->pin.page;
            bool separated=!cursor->pin.cache_write.entry &&
                ((mapped ^ source_address)&index_mask);
            if (separated) copy_to_pinned_page(cursor->pin.page,kernel_source,size);
            kernel_uaccess_write_cursor_finish(cursor);
            if (separated) {
                *bytes_copied=size;
                return KERNEL_UACCESS_STATUS_OK;
            }
        }
#endif
        return local_copy(mm,user_destination,(void *)kernel_source,size,bytes_copied,1);
    }
#endif

    user_destination = canonical;
    while (copied < size) {
        unsigned char *page;
        uint64_t current = user_destination + (uint64_t)copied;
        size_t offset = (size_t)(current & BOAROS_PAGE_MASK);
        size_t chunk = (size_t)BOAROS_PAGE_SIZE - offset;
        enum kernel_uaccess_status status;

        if (chunk > size - copied) {
            chunk = size - copied;
        }
        uint64_t virtual_page = current & ~BOAROS_PAGE_MASK;
        if (!cursor->pin.registration || cursor->pin.mm != mm ||
            cursor->virtual_page != virtual_page) {
            kernel_uaccess_write_cursor_finish(cursor);
            status = kernel_uaccess_pin_user_page(mm,current,KERNEL_MM_WRITE,&cursor->pin);
#if defined(__loongarch__)
            if (status == KERNEL_UACCESS_STATUS_FAULT) {
                size_t done;
                status = access_status(kernel_mm_copy_local_secret(mm,current,(void *)(source+copied),
                    chunk,USER_COPY_OUT,&done));
                copied += done;
                COST_ADD(COPY_TO_USER,done);
                if (!status) continue;
            }
#endif
            if (status != KERNEL_UACCESS_STATUS_OK) {
                *bytes_copied = copied;
                return status;
            }
            cursor->virtual_page = virtual_page;
        }
        page = cursor->pin.page;
        copy_to_pinned_page(page+offset,source+copied,chunk);
        copied += chunk;
    }

    *bytes_copied = copied;
    return KERNEL_UACCESS_STATUS_OK;
}

static inline enum kernel_uaccess_status copy_to_user_cursor(
    struct kernel_mm *mm, uint64_t user_destination, const void *kernel_source,
    size_t size, size_t *bytes_copied)
{
    struct kernel_uaccess_write_cursor cursor = {0};
    enum kernel_uaccess_status status=kernel_uaccess_write_cursor_copy(
        mm,&cursor,user_destination,kernel_source,size,bytes_copied);
    kernel_uaccess_write_cursor_finish(&cursor);
    return status;
}

static __attribute__((noinline)) enum kernel_uaccess_status copy_to_user_pair(
    struct kernel_mm *mm,uint64_t destination,const unsigned char *source,
    size_t size,size_t first,size_t *copied)
{
    struct kernel_mm_user_pin pins[2]={{0}};
    unsigned count;
    *copied=0;
    enum kernel_uaccess_status access=kernel_uaccess_pin_user_pair(mm,destination,
        destination+first,KERNEL_MM_WRITE,pins,&count);
#if defined(__loongarch__)
    if (access==KERNEL_UACCESS_STATUS_FAULT)
        return copy_to_user_cursor(mm,destination,source,size,copied);
#endif
    if (access) return access;
    copy_to_pinned_page((unsigned char *)pins[0].page+(destination&BOAROS_PAGE_MASK),source,first);
    if (count==2) {
        copy_to_pinned_page(pins[1].page,source+first,size-first);
        kernel_mm_unpin_user_pair(pins);
        *copied=size;
        return KERNEL_UACCESS_STATUS_OK;
    }
    kernel_mm_unpin_user_page(pins);
    access=copy_to_user_cursor(mm,destination+first,source+first,size-first,copied);
    *copied+=first;
    return access;
}

#if defined(__loongarch__)
enum kernel_uaccess_status kernel_put_user_pair(struct kernel_mm *mm, uint64_t address,
    uint64_t first, uint64_t second)
{
    size_t copied = 0;
    if (!(address & 7U) && !user_range_check(address, 16) && local_user_mm(mm)) {
        struct la_uaccess_result result;
        {
            COST_SCOPE(copy, UACCESS_COPY_TICKS);
            result = la_put_user_pair((void *)(uintptr_t)address, first, second);
            COST_ADD(UACCESS_COPY_BYTES, 16 - result.remaining);
        }
        if (!result.remaining) {
            COST_ADD(COPY_TO_USER, 16);
            return KERNEL_UACCESS_STATUS_OK;
        }
        uint64_t pair[] = {first, second};
        return local_copy_slow(mm, address, pair, sizeof(pair), &copied, 1, result);
    }
    uint64_t pair[] = {first, second};
    enum kernel_uaccess_status status = kernel_copy_to_user(mm, address, pair, sizeof(pair), &copied);
    return !status && copied != sizeof(pair) ? KERNEL_UACCESS_STATUS_STATE : status;
}
#endif

enum kernel_uaccess_status kernel_copy_to_user(
    struct kernel_mm *mm, uint64_t user_destination, const void *kernel_source,
    size_t size, size_t *bytes_copied)
{
#if ARCH_UACCESS_NATIVE
    /* The active caller needs no pin cursor for a one-shot copy. The
     * fault resolver still handles an absent or protected destination. */
    int native = local_user_mm(mm);
    if (native && size && kernel_source && bytes_copied
#if BOAROS_MAX_CPUS == 1 && defined(__riscv)
        /* Keep the cursor's alternate translation for whole-page copies. */
        && size != BOAROS_PAGE_SIZE
#endif
        ) {
        if (kernel_user_range_check(user_destination,size)) {
            *bytes_copied = 0;
            return KERNEL_UACCESS_STATUS_FAULT;
        }
        return local_copy(mm,user_destination,(void *)kernel_source,size,bytes_copied,1);
    }
#endif
    size_t first=BOAROS_PAGE_SIZE-(user_destination&BOAROS_PAGE_MASK);
#if defined(__loongarch__)
    /* A bounded copy can finish under page-table read protection. The pin
     * path is for copies that need to continue after releasing it. */
    if (size && size <= first && mm && kernel_source && bytes_copied) {
        *bytes_copied = 0;
        if (user_range_check(user_destination, size))
            return KERNEL_UACCESS_STATUS_FAULT;
        if (size<=KERNEL_MM_READY_COPY_BYTES && copy_ready_short(mm,user_destination,
            (void *)kernel_source,size,USER_COPY_OUT,bytes_copied)) {
            COST_ADD(COPY_TO_USER,size);
            return KERNEL_UACCESS_STATUS_OK;
        }
        struct kernel_mm_user_pin pin = {0};
        enum kernel_uaccess_status status =
            pin_user_prefix(mm, user_destination, 0, KERNEL_MM_WRITE, &pin, NULL);
        if (status == KERNEL_UACCESS_STATUS_FAULT) {
            status = access_status(kernel_mm_copy_local_secret(mm, user_destination,
                (void *)kernel_source, size, USER_COPY_OUT, bytes_copied));
            COST_ADD(COPY_TO_USER, *bytes_copied);
        } else if (status == KERNEL_UACCESS_STATUS_OK) {
            copy_to_pinned_page((unsigned char *)pin.page + (user_destination & BOAROS_PAGE_MASK),
                                kernel_source, size);
            kernel_mm_unpin_user_page(&pin);
            *bytes_copied = size;
        }
        return status;
    }
#endif
    if (size>first && size-first<=BOAROS_PAGE_SIZE && mm && kernel_source &&
        bytes_copied && !kernel_user_range_check(user_destination,size)
#if ARCH_UACCESS_NATIVE
        && !native
#endif
        )
        return copy_to_user_pair(mm,user_destination,kernel_source,size,first,bytes_copied);
    return copy_to_user_cursor(mm,user_destination,kernel_source,size,bytes_copied);
}

enum kernel_uaccess_status kernel_copy_from_user(
    struct kernel_mm *mm,
    void *kernel_destination,
    uint64_t user_source,
    size_t size,
    size_t *bytes_copied
    )
{
    unsigned char *destination = kernel_destination;
    size_t copied = 0U;

    if (mm == 0 || bytes_copied == 0 ||
        (size != 0U && kernel_destination == 0)) {
        return KERNEL_UACCESS_STATUS_INVALID_ARGUMENT;
    }
    if (size == 0U) {
        *bytes_copied = 0U;
        return KERNEL_UACCESS_STATUS_OK;
    }
    uint64_t canonical = kernel_user_access_address(user_source);
    if (user_range_check(canonical, size) !=
        KERNEL_UACCESS_STATUS_OK) {
        *bytes_copied = 0U;
        return KERNEL_UACCESS_STATUS_FAULT;
    }

#if ARCH_UACCESS_NATIVE
    if (local_user_mm(mm)) return local_copy(mm,user_source,kernel_destination,size,bytes_copied,0);
#endif
    user_source = canonical;
#if defined(__loongarch__)
    if (size<=KERNEL_MM_READY_COPY_BYTES && size<=BOAROS_PAGE_SIZE-(user_source&BOAROS_PAGE_MASK) &&
        copy_ready_short(mm,user_source,kernel_destination,size,USER_COPY_IN,bytes_copied)) {
        COST_ADD(COPY_FROM_USER,size);COST_IO_ADD(3,size);
        return KERNEL_UACCESS_STATUS_OK;
    }
#endif

    while (copied < size) {
        struct kernel_mm_user_pin pin = {0};
        unsigned char *page;
        uint64_t current = user_source + (uint64_t)copied;
        size_t offset = (size_t)(current & BOAROS_PAGE_MASK);
        size_t chunk = (size_t)BOAROS_PAGE_SIZE - offset;
        enum kernel_uaccess_status status;

        if (chunk > size - copied) {
            chunk = size - copied;
        }
        status = kernel_uaccess_pin_user_page(mm,current,KERNEL_MM_READ,&pin);
#if defined(__loongarch__)
        if (status == KERNEL_UACCESS_STATUS_FAULT) {
            size_t done;
            status = access_status(kernel_mm_copy_local_secret(mm,current,destination+copied,
                chunk,USER_COPY_IN,&done));
            copied += done;
            COST_ADD(COPY_FROM_USER,done); COST_IO_ADD(3,done);
            if (!status) continue;
        }
#endif
        if (status != KERNEL_UACCESS_STATUS_OK) {
            *bytes_copied = copied;
            return status;
        }
#if BOAROS_COST_DIAGNOSTICS
        struct kernel_cost_tag memory_tag = kernel_cost_capture();
        uint64_t memory_start = kernel_cost_clock();
#endif
        page = pin.page;
        memcpy(destination + copied, page + offset, chunk);
#if BOAROS_COST_DIAGNOSTICS
        uint64_t memory_elapsed = kernel_cost_clock() - memory_start;
        kernel_cost_add_tag(memory_tag, COST_UACCESS_COPY_TICKS, memory_elapsed);
        kernel_cost_add_tag(memory_tag, COST_UACCESS_COPY_BYTES, chunk);
#endif
        kernel_mm_unpin_user_page(&pin);
        COST_ADD(COPY_FROM_USER, chunk); COST_IO_ADD(3, chunk);
        copied += chunk;
    }

    *bytes_copied = copied;
    return KERNEL_UACCESS_STATUS_OK;
}


enum kernel_uaccess_status kernel_user_cmpxchg_u32(
    struct kernel_mm *mm, uint64_t user_address,
    uint32_t expected, uint32_t desired, uint32_t *observed)
{
    struct kernel_mm_user_pin pin = {0};
    unsigned char *page;
    uint32_t current = expected;
    enum kernel_uaccess_status status;

    if (mm == 0 || observed == 0)
        return KERNEL_UACCESS_STATUS_INVALID_ARGUMENT;
    if ((user_address & 3U) != 0U ||
        kernel_user_range_check(user_address, sizeof(uint32_t)) !=
            KERNEL_UACCESS_STATUS_OK)
        return KERNEL_UACCESS_STATUS_FAULT;
    status = kernel_uaccess_pin_user_page(mm, user_address, KERNEL_MM_WRITE, &pin);
    if (status != KERNEL_UACCESS_STATUS_OK) return status;
    page = pin.page;
    (void)__atomic_compare_exchange_n(
        (uint32_t *)(void *)(page + (user_address & BOAROS_PAGE_MASK)),
        &current, desired, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    kernel_mm_unpin_user_page(&pin);
    *observed = current;
    return KERNEL_UACCESS_STATUS_OK;
}

enum kernel_uaccess_status kernel_copy_string_from_user(
    struct kernel_mm *mm,
    char *kernel_destination,
    uint64_t user_source,
    size_t capacity,
    size_t *string_length)
{
    size_t copied = 0U;

    if (mm == 0 || kernel_destination == 0 || capacity == 0U ||
        string_length == 0) {
        return KERNEL_UACCESS_STATUS_INVALID_ARGUMENT;
    }
    *string_length = 0U;
    uint64_t canonical = kernel_user_access_address(user_source);
    if (canonical >= ARCH_MMU_USER_LIMIT) {
        return KERNEL_UACCESS_STATUS_FAULT;
    }

#if ARCH_UACCESS_NATIVE
    if (local_user_mm(mm)) return local_string(mm,kernel_destination,user_source,capacity,string_length);
#endif
    user_source = canonical;
#if defined(__loongarch__)
    size_t first=BOAROS_PAGE_SIZE-(user_source&BOAROS_PAGE_MASK);
    if (first>capacity) first=capacity;
    if (first>KERNEL_MM_SHORT_COPY_BYTES) first=KERNEL_MM_SHORT_COPY_BYTES;
    if (copy_ready_short(mm,user_source,kernel_destination,first,USER_COPY_STRING,&copied) &&
        copied<first) {
        *string_length=copied;
        return KERNEL_UACCESS_STATUS_OK;
    }
#endif

    while (copied < capacity) {
        struct kernel_mm_user_pin pin = {0};
        unsigned char *page;
        uint64_t current = user_source + (uint64_t)copied;
        size_t offset;
        size_t chunk;
        size_t index;
        enum kernel_uaccess_status status;

        if (current < user_source || current >= ARCH_MMU_USER_LIMIT) {
            *string_length = copied;
            return KERNEL_UACCESS_STATUS_FAULT;
        }
        offset = (size_t)(current & BOAROS_PAGE_MASK);
        chunk = (size_t)BOAROS_PAGE_SIZE - offset;
        if (chunk > capacity - copied) {
            chunk = capacity - copied;
        }
        if ((uint64_t)chunk > ARCH_MMU_USER_LIMIT - current) {
            chunk = (size_t)(ARCH_MMU_USER_LIMIT - current);
        }
        status = kernel_uaccess_pin_user_page(mm,current,KERNEL_MM_READ,&pin);
#if defined(__loongarch__)
        if (status == KERNEL_UACCESS_STATUS_FAULT) {
            size_t done;
            status = access_status(kernel_mm_copy_local_secret(mm,current,kernel_destination+copied,
                chunk,USER_COPY_STRING,&done));
            copied += done;
            if (!status) {
                if (done == chunk) continue;
                *string_length = copied;
                return KERNEL_UACCESS_STATUS_OK;
            }
        }
#endif
        if (status != KERNEL_UACCESS_STATUS_OK) {
            *string_length = copied;
            return status;
        }
        page = pin.page;
        for (index = 0U; index < chunk; index++) {
            char byte = (char)page[offset + index];

            kernel_destination[copied] = byte;
            if (byte == '\0') {
                kernel_mm_unpin_user_page(&pin);
                *string_length = copied;
                return KERNEL_UACCESS_STATUS_OK;
            }
            copied++;
        }
        kernel_mm_unpin_user_page(&pin);
    }

    *string_length = copied;
    return KERNEL_UACCESS_STATUS_TOO_LONG;
}
