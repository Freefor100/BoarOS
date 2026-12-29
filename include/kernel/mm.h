#ifndef BOAROS_KERNEL_MM_H
#define BOAROS_KERNEL_MM_H

#include <kernel/physical_page.h>
#include <kernel/vma.h>
#include <kernel/page_cache.h>
#include <kernel/avl.h>

#include <stdint.h>

struct kernel_open_file_description;
struct kernel_vfs_path;
struct kernel_elf64_source;
struct kernel_io_context;
struct kernel_mm_record;
struct kernel_mm_file_source;
struct kernel_mm_elf_source;
struct kernel_heap;
struct kernel_futex_key;

#define KERNEL_MM_READ (UINT32_C(1) << 0U)
#define KERNEL_MM_WRITE (UINT32_C(1) << 1U)
#define KERNEL_MM_EXECUTE (UINT32_C(1) << 2U)
#define KERNEL_MM_USER (UINT32_C(1) << 3U)
#define KERNEL_MM_BTI (UINT32_C(1) << 4U) /* AArch64 mapping attribute. */
#define KERNEL_MM_MTE (UINT32_C(1) << 5U) /* AArch64 tagged mapping attribute. */
#define KERNEL_MM_GCS (UINT32_C(1) << 6U) /* AArch64 control-stack mapping type. */
#define KERNEL_MM_GCS_ACCESS (UINT32_C(1) << 7U) /* An architected control-stack access fault. */

/* Architecture-neutral placement policy used by anonymous mmap. */
#define KERNEL_MM_MAP_FIXED (UINT32_C(1) << 0U)
#define KERNEL_MM_MAP_FIXED_NOREPLACE (UINT32_C(1) << 1U)
#define KERNEL_MM_MAP_SHARED (UINT32_C(1) << 2U)
#define KERNEL_MM_MAP_GROWSDOWN (UINT32_C(1) << 4U)
#define KERNEL_MM_MAP_NO_MAYWRITE (UINT32_C(1) << 5U)
#define KERNEL_MM_MAP_NO_MAYEXEC (UINT32_C(1) << 6U)
#define KERNEL_MM_MAP_LOCKED (UINT32_C(1) << 3U)
#define KERNEL_MM_MAP_DROPPABLE (UINT32_C(1) << 7U)

enum kernel_mm_status {
    KERNEL_MM_STATUS_OK = 0,
    KERNEL_MM_STATUS_INVALID_ARGUMENT,
    KERNEL_MM_STATUS_NO_MEMORY,
    KERNEL_MM_STATUS_NOT_MAPPED,
    KERNEL_MM_STATUS_PAGE_ACCESS,
    KERNEL_MM_STATUS_ADDRESS_SPACE,
    KERNEL_MM_STATUS_CLEANUP_REQUIRED,
    KERNEL_MM_STATUS_STATE,
    KERNEL_MM_STATUS_CONFLICT,
    KERNEL_MM_STATUS_BUS_FAULT,
    KERNEL_MM_STATUS_ACCESS,
    KERNEL_MM_STATUS_LOCK_LIMIT,
    KERNEL_MM_STATUS_LOCK_PERMISSION,
    KERNEL_MM_STATUS_SEALED,
};

enum kernel_mm_state {
    KERNEL_MM_EMPTY = 0,
    KERNEL_MM_LIVE,
    KERNEL_MM_MOVED,
    KERNEL_MM_RELEASED,
    KERNEL_MM_CLEANUP,
};

enum kernel_mm_cleanup_stage {
    KERNEL_MM_CLEANUP_NONE = 0,
    KERNEL_MM_CLEANUP_VMAS,
    KERNEL_MM_CLEANUP_FILE_SOURCES,
    KERNEL_MM_CLEANUP_ELF_SOURCES,
    KERNEL_MM_CLEANUP_RECORD,
};

/* 句柄拥有MM记录引用，lookup返回映射快照而不取得物理页pin。
 * 所有映射编辑共用gate，PTE/resident/许可由MM raw写资格发布；驻留pin共享短读资格。
 * 掌握待退休地址转换的处理器核确认失效后才回收，实际后端I/O留在CPU0。句柄不能被其他执行者并发move/release。
 * MM引用只保证记录存活，lookup快照不能代替访问片段的实际页引用。 */
struct kernel_mm {
    struct physical_page_allocator *allocator;
    struct kernel_mm_record *record;
    uint64_t record_page_address; /* 只用于归还记录页。 */
    enum kernel_mm_state state;
    enum kernel_mm_cleanup_stage cleanup_stage;
};
#if !defined(BOAROS_ARCH_LOONGARCH)
/* Publish instruction stores; LOCAL defers other CPUs until their next MM entry. */
enum kernel_mm_status kernel_mm_flush_instructions(struct kernel_mm *, int local_only);
#endif
unsigned kernel_mm_membarrier_registrations(const struct kernel_mm *);
void kernel_mm_membarrier_register(struct kernel_mm *, unsigned);
unsigned kernel_mm_membarrier_active(const struct kernel_mm *);
extern uint32_t kernel_mm_retired_sources_pending;
/* First member of an owned address-space record. */
struct kernel_mm_retired_sources {
    _Atomic(struct kernel_mm_file_source *) files;
    _Atomic(struct kernel_mm_elf_source *) elf;
};
static inline int kernel_mm_has_retired_sources_ordered(const struct kernel_mm *mm, int order)
{
    const struct kernel_mm_retired_sources *sources = (const void *)mm->record;
    return sources && (__atomic_load_n(&sources->files, order) ||
        __atomic_load_n(&sources->elf, order));
}
static inline int kernel_mm_has_retired_sources(const struct kernel_mm *mm)
{ return kernel_mm_has_retired_sources_ordered(mm, __ATOMIC_ACQUIRE); }
enum kernel_mm_status kernel_mm_check_files_domain(const struct kernel_mm *, const struct kernel_heap *);

struct kernel_mm_mapping {
    uint64_t physical_address;
    uint32_t permissions, order;
};

/* resident片段的实际页owner；caller的LIVE MM句柄须保持到unpin。
 * lookup、权限许可与acquire在同一MM raw读资格内完成，复制在资格外进行。
 * pin不固定映射身份/内容；不能复制token，也不能由另一任务归还。
 * 普通归还不取MM raw；关闭期间最后一次归还与等待登记同步后唤醒排空者。
 * 非resident/COW权限返回NOT_MAPPED/ACCESS，由caller fault后重新pin。
 * token首次使用须零初始化，成功才发布；失败不修改输出。重复pin或非法unpin fatal。
 * 自持同一MM pin时，需gate的操作只尝试取得，忙时返回CONFLICT；新pin许可
 * 已关闭也返回CONFLICT。先归还原pin再重试，不能在保留pin时等待排空它的owner。
 * 无争用munmap仍允许自持pin；需要排空自身pin的mprotect/fork仍是非法上下文。 */
struct kernel_mm_user_pin {
    const struct kernel_mm *mm;
    struct kernel_mm_record *record;
    struct kernel_io_context *owner;
    struct kernel_mm_user_pin *registration;
    struct kernel_mm_user_pin *owner_next;
    struct kernel_mm_user_pin **owner_previous;
    void *page;
    uint64_t physical_address; /* addressed base-page PA, preserves futex identity */
    uint64_t owner_address;    /* compound buddy head retained until unpin */
    uint32_t access, order;
    struct kernel_page_cache_write_borrow cache_write;
};
/* Resolve a missing private page and lend its actual owner at publication;
 * shared/file writers retain their final permission/alias recheck. */
enum kernel_mm_status kernel_mm_resolve_user_pin(struct kernel_mm *,uint64_t,
    uint32_t,struct kernel_mm_user_pin *);

enum kernel_mm_status kernel_mm_pin_user_page(
    const struct kernel_mm *, uint64_t address, uint32_t access,
    struct kernel_mm_user_pin *);
/* Resident-only borrow for non-sleeping probes. Closed admission is CONFLICT;
 * no page is faulted in and no MM editor is waited for. */
enum kernel_mm_status kernel_mm_try_pin_user_page(const struct kernel_mm *,
    uint64_t address,uint32_t access,struct kernel_mm_user_pin *);
/* Fetch one aligned instruction from a resident executable mapping. */
enum kernel_mm_status kernel_mm_try_read_user_instruction(const struct kernel_mm *,
    uint64_t pc, uint32_t *instruction);
/* Resident writable RAM only. ACCESS/NOT_MAPPED prove an invalid destination;
 * CONFLICT means that fault handling or a blocking owner would be needed. */
enum kernel_mm_status kernel_mm_try_pin_ready_user_write(const struct kernel_mm *,
    uint64_t address,struct kernel_mm_user_pin *);
void kernel_mm_unpin_user_page(struct kernel_mm_user_pin *);
/* Borrow the first page, plus an already accessible second page. Only the
 * first address can wait; a missing second page leaves a usable prefix. */
enum kernel_mm_status kernel_mm_pin_user_pair(const struct kernel_mm *,
    uint64_t first, uint64_t second, uint32_t access,
    struct kernel_mm_user_pin pins[2], unsigned *count);
void kernel_mm_unpin_user_pair(struct kernel_mm_user_pin pins[2]);
/* Lend a contiguous accessible prefix without resolving a fault or waiting
 * for an address-space editor. The caller releases the returned prefix. */
#define KERNEL_MM_USER_READ_BATCH 16U
unsigned kernel_mm_try_pin_user_read_batch(const struct kernel_mm *, uint64_t first,
    unsigned count, struct kernel_mm_user_pin *);
void kernel_mm_unpin_user_read_batch(struct kernel_mm_user_pin *, unsigned count);

#if (defined(__riscv) || defined(__loongarch__)) && BOAROS_MAX_CPUS == 1
struct kernel_mm_copy_target {
    void *data;
    uint64_t physical;
};
/* Complete a prefix of whole destination pages using the current user MM. */
unsigned kernel_mm_copy_from_ready_user_pages(const struct kernel_mm *, uint64_t address,
    const struct kernel_mm_copy_target *, unsigned count);
#endif
#if defined(__loongarch__) && BOAROS_MAX_CPUS == 1
struct kernel_mm_copy_source_page {
    const void *data;
    uint64_t physical;
};
/* The caller holds each cache source until return. */
unsigned kernel_mm_copy_cache_to_ready_user_pages(const struct kernel_mm *, uint64_t address,
    const struct kernel_mm_copy_source_page *, unsigned count);
bool kernel_mm_copy_cache_to_ready_user_pages_exact(const struct kernel_mm *, uint64_t address,
    const struct kernel_mm_copy_source_page *, unsigned count);
#endif

#if defined(__riscv) || defined(__loongarch__) || BOAROS_MAX_CPUS == 1
#define KERNEL_MM_COPY_READY_PAGES 16U
#endif
#if defined(__riscv) && BOAROS_MAX_CPUS > 1
bool kernel_mm_copy_to_ready_user_iov_pages_exact(struct kernel_mm *,
    const struct kernel_uaccess_iovec *, unsigned vectors,
    const void *const *source, unsigned count);
#elif defined(__loongarch__) && BOAROS_MAX_CPUS > 1
/* Copy the entire aligned run, or leave the destination untouched. */
bool kernel_mm_copy_to_ready_user_run(struct kernel_mm *, uint64_t address,
    const void *const *, unsigned count);
#define KERNEL_MM_LOONGARCH_SHORT_COPY_PAGES 4U
/* A short run of resident user pages can be copied without taking pins. */
bool kernel_mm_copy_from_ready_user_run(const struct kernel_mm *, uint64_t address,
    void *const *target, unsigned count);
#endif
#if defined(__riscv) && BOAROS_MAX_CPUS == 1
/* Resident writable base pages, excluding shared file-write aliases. */
unsigned kernel_mm_copy_to_ready_user_pages(struct kernel_mm *, uint64_t first,
    const void *const *source, unsigned count);
bool kernel_mm_copy_to_ready_user_pages_exact(struct kernel_mm *, uint64_t first,
    const void *const *source, unsigned count);
#endif
#if defined(__riscv)
/* Copy one page of resident user data into a private, unpublished page. */
bool kernel_mm_copy_ready_to_private_page(const struct kernel_mm *, uint64_t address,
    void *destination);
#endif
#if defined(__riscv) && BOAROS_MAX_CPUS == 1
/* Copy complete cache pages to a missing, writable shared-anonymous prefix. */
unsigned kernel_mm_copy_to_missing_anon_pages(struct kernel_mm *, uint64_t first,
    const void *const *source, unsigned count);
#endif

/* Caller retains an independently acquired MM owner through faults and copy.
 * force is debugger access through VM_MAY*: readonly private stores resolve
 * COW without changing VMA/PTE permissions. Errors retain the true prefix. */
int kernel_mm_remote_transfer(struct kernel_mm *, uint64_t address, void *buffer,
    size_t length, int writing, int force, size_t *copied);
#if defined(BOAROS_ARCH_AARCH64)
/* One base page of a stopped target. A zero count validates the location. */
int kernel_mm_remote_mte_tags(struct kernel_mm *, uint64_t address, unsigned char *tags,
                             size_t count, int writing);
/* The core writer owns a frozen MM. Missing or uninitialized pages have zero tags. */
int kernel_mm_core_mte_tags(struct kernel_mm *, uint64_t address, uint64_t *tags);
#endif

/* Fatal-exit caller has stopped every MM user. Fail rather than overlap an
 * existing remote writer; subsequent ptrace/process_vm writes are rejected. */
unsigned kernel_mm_coredump_filter_get(const struct kernel_mm *);
void kernel_mm_coredump_filter_set(struct kernel_mm *, unsigned);
unsigned kernel_mm_thp_disable_get(const struct kernel_mm *);
void kernel_mm_thp_disable_set(struct kernel_mm *, unsigned);
int kernel_mm_core_begin(struct kernel_mm *);
void kernel_mm_core_end(struct kernel_mm *);
/* Pair around a process_vm request while its independent MM owner lives.
 * Exceptional syscall exit must end this registration before releasing MM. */
int kernel_mm_core_remote_begin(struct kernel_mm *);
void kernel_mm_core_remote_end(struct kernel_mm *);

/* Source owner and handle remain stable through this non-sleeping acquire.
 * Success creates another independently owned reference to the same MM. */
enum kernel_mm_status kernel_mm_acquire(
    struct kernel_mm *destination,
    const struct kernel_mm *source);

/* Success creates an independent address space sharing private pages by COW. */
enum kernel_mm_status kernel_mm_fork(
    struct kernel_mm *destination,
    struct kernel_mm *source);

/* On success also return the child's hardware context to its creator. */
enum kernel_mm_status kernel_mm_fork_context(struct kernel_mm *destination,
    struct kernel_mm *source, uint64_t *context);

/* Success consumes a LIVE or CLEANUP source without changing its refcount. */
enum kernel_mm_status kernel_mm_move(
    struct kernel_mm *destination,
    struct kernel_mm *source);

enum kernel_mm_status kernel_mm_lookup(
    const struct kernel_mm *mm,
    uint64_t virtual_address,
    struct kernel_mm_mapping *mapping);

/*
 * VMA metadata is enabled exactly once while this MM has one owner.  heap is
 * borrowed and must outlive the MM, including every cleanup retry.
 */
enum kernel_mm_status kernel_mm_vma_enable(
    struct kernel_mm *mm,
    struct kernel_heap *heap);

enum kernel_mm_status kernel_mm_vma_insert_anon(
    struct kernel_mm *mm,
    uint64_t start,
    uint64_t end,
    uint32_t permissions,
    enum kernel_vma_role role,
    enum kernel_vma_fault_policy fault_policy);

/* Maps normalized PT_LOAD runs and keeps one source reference in this MM.
 * Execute attributes only apply to executable runs. */
enum kernel_mm_status kernel_mm_map_elf_source(
    struct kernel_mm *mm,
    struct kernel_elf64_source *source,
    uint64_t load_bias, uint32_t execute_attributes);

/* The main executable is a distinct MM owner, independent of PT_INTERP. */
enum kernel_mm_status kernel_mm_set_executable(
    struct kernel_mm *mm, struct kernel_open_file_description *file);
enum kernel_mm_status kernel_mm_executable_path_acquire(
    const struct kernel_mm *mm, struct kernel_vfs_path **owner);

struct kernel_mm_proc_memory {
    uint64_t virtual_bytes;
    uint64_t locked_bytes;
    uint64_t resident_pages;
    uint64_t start_code, end_code, start_stack;
};
enum kernel_mm_status kernel_mm_set_exec_layout(
    struct kernel_mm *mm, uint64_t start_code, uint64_t end_code,
    uint64_t start_stack);
enum kernel_mm_status kernel_mm_proc_memory_snapshot(
    const struct kernel_mm *mm, struct kernel_mm_proc_memory *snapshot);

enum kernel_mm_advice {
    KERNEL_MM_ADVICE_NORMAL = 0,
    KERNEL_MM_ADVICE_RANDOM = 1,
    KERNEL_MM_ADVICE_SEQUENTIAL = 2,
    KERNEL_MM_ADVICE_WILLNEED = 3,
    KERNEL_MM_ADVICE_DONTNEED = 4,
    KERNEL_MM_ADVICE_FREE = 8,
    KERNEL_MM_ADVICE_REMOVE = 9,
    KERNEL_MM_ADVICE_DONTFORK = 10, KERNEL_MM_ADVICE_DOFORK = 11,
    KERNEL_MM_ADVICE_HUGEPAGE = 14, KERNEL_MM_ADVICE_NOHUGEPAGE = 15,
    KERNEL_MM_ADVICE_DONTDUMP = 16, KERNEL_MM_ADVICE_DODUMP = 17,
    KERNEL_MM_ADVICE_WIPEONFORK = 18, KERNEL_MM_ADVICE_KEEPONFORK = 19,
    KERNEL_MM_ADVICE_COLD = 20, KERNEL_MM_ADVICE_PAGEOUT = 21,
    KERNEL_MM_ADVICE_POPULATE_READ = 22, KERNEL_MM_ADVICE_POPULATE_WRITE = 23,
    KERNEL_MM_ADVICE_DONTNEED_LOCKED = 24, KERNEL_MM_ADVICE_COLLAPSE = 25,
};
int kernel_mm_madvise(struct kernel_mm *, uint64_t, uint64_t, int32_t advice);
/* Existing mapping; access=0 selects mmap population rather than strict READ/WRITE. */
int kernel_mm_populate(struct kernel_mm *, uint64_t start, uint64_t end, uint32_t access);
/* Reclaim anonymous MADV_FREE pages without waiting on a busy MM. */
uint64_t kernel_mm_reclaim_lazy(struct physical_page_allocator *, uint64_t pages,
                                uint64_t *mappings_detached);
int kernel_mm_mlock(struct kernel_mm *, uint64_t, uint64_t, uint32_t flags);
int kernel_mm_munlock(struct kernel_mm *, uint64_t, uint64_t);
int kernel_mm_mlockall(struct kernel_mm *, uint32_t flags);
int kernel_mm_munlockall(struct kernel_mm *);
/* At most 16 pages; no page is faulted in. The completed prefix is returned. */
int kernel_mm_mincore(struct kernel_mm *, uint64_t, unsigned, unsigned char *, unsigned *);

/* The descriptor retains the address-space record, not its mappings. */
struct kernel_mm_pagemap {
    struct kernel_mm_record *record;
    struct physical_page_allocator *allocator;
    uint64_t record_page;
};
/* The I/O owner may outlive the originating virtual mapping. This token
 * retains the actual page and, for private memory, its fork index. */
struct kernel_mm_long_pin {
    struct kernel_mm_pagemap owner;
    struct kernel_avl_node index;
    void *page;
    uint64_t physical;
};
int kernel_mm_long_pin_acquire(struct kernel_mm *, uint64_t, struct kernel_mm_long_pin *);
void kernel_mm_long_pin_release(struct kernel_mm_long_pin *);
#define KERNEL_MM_PAGEMAP_BATCH 16U
void kernel_mm_pagemap_hold(const struct kernel_mm *, struct kernel_mm_pagemap *);
void kernel_mm_pagemap_put(struct kernel_mm_pagemap *);
int kernel_mm_pagemap_live(const struct kernel_mm_pagemap *);
struct physical_page_compaction;
uint64_t kernel_mm_compact_private(struct kernel_mm_pagemap *, struct physical_page_compaction *);
void kernel_memory_compact(struct physical_page_allocator *);
int kernel_mm_pagemap_read(const struct kernel_mm_pagemap *, uint64_t first_page,
    unsigned, int show_pfn, uint64_t *, unsigned *);

/* Returns NOT_MAPPED for a valid address outside all VMAs. */
enum kernel_mm_status kernel_mm_vma_lookup(
    const struct kernel_mm *mm,
    uint64_t virtual_address,
    struct kernel_vma *vma);

/* Scheduler-owned live users, independent of deferred resource cleanup. */
void kernel_mm_add_user(struct kernel_mm *mm);
uint32_t kernel_mm_user_count(const struct kernel_mm *mm);
uint32_t kernel_mm_remove_user(struct kernel_mm *mm);

/* 最多两个key及一个用户字pin；private key由存活MM身份与VA取得，驻留pin
 * 仅用metadata协议，共享key另以gate固定整组映射视图。access为0时不pin，
 * 否则pin_index指定READ/WRITE的字。缺页/COW在发布输出前完成，不保留
 * 部分pin或后备引用跨MM等待。成功后caller先结束桶操作再归还pin。 */
enum kernel_mm_status kernel_mm_prepare_futex(
    struct kernel_mm *, const uint64_t *addresses, unsigned count, int shared,
    unsigned pin_index, uint32_t access, struct kernel_futex_key *keys,
    struct kernel_mm_user_pin *pin);

/* 已保留key的登记阶段只尝试当前映射/pin；CONFLICT要求先结束token再准备。 */
enum kernel_mm_status kernel_mm_try_futex_pin(struct kernel_mm *,uint64_t,int,uint32_t,
    const struct kernel_futex_key *,struct kernel_mm_user_pin *);

/* private WAIT在桶操作内读取已对齐用户字；metadata短读覆盖整个原子读，
 * 不fault/分配或借出页指针。冷页、撤读权限或全pin关闭返回CONFLICT，
 * caller先结束桶操作，再沿prepare_futex准备并重试；失败不修改value。 */
enum kernel_mm_status kernel_mm_try_futex_read(struct kernel_mm *, uint64_t, uint32_t *);
#if (defined(__riscv) || defined(BOAROS_ARCH_AARCH64) || defined(__loongarch__)) && \
    BOAROS_MAX_CPUS > 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
#define KERNEL_MM_LOCAL_FUTEX_LOAD 1
/* Caller keeps local interrupts masked on the active CPU. Reuse the resident
 * hardware translation without taking record->metadata, verifying generation,
 * pin-admission and secretmem state around the load. */
int kernel_mm_try_futex_read_local(struct kernel_mm *, uint64_t, uint32_t *);
#endif

#if BOAROS_MAX_CPUS == 1 && !BOAROS_LOCK_DEBUG && !BOAROS_COST_DIAGNOSTICS
/* With IRQs masked, try a resident shared key and optionally read its word.
 * Success owns the backing reference. A waiter must publish without sleeping
 * or drop the key and reacquire both key and word through the ordinary path. */
enum kernel_mm_status kernel_mm_try_resident_shared_futex(struct kernel_mm *,
    uint64_t, struct kernel_futex_key *, uint32_t *);
#endif

/* Unique for the lifetime of the kernel, including after MM page reuse. */
enum kernel_mm_status kernel_mm_futex_id(
    const struct kernel_mm *mm, uint64_t *identity);

struct kernel_memory_limits;
/* Initial main ELF byte boundaries are independent of later VMA edits. */
enum kernel_mm_status kernel_mm_set_data_layout(struct kernel_mm *, uint64_t, uint64_t);
enum kernel_mm_status kernel_mm_check_memory_limits(const struct kernel_mm *,
    const struct kernel_memory_limits *);

/* Initializes the exact Linux program break for a newly loaded image. */
enum kernel_mm_status kernel_mm_brk_initialize(
    struct kernel_mm *mm,
    uint64_t start,
    uint64_t limit);

/* A nonzero floor selects the legacy bottom-up layout at exec. */
enum kernel_mm_status kernel_mm_mmap_layout_initialize(
    struct kernel_mm *mm, uint64_t base, uint64_t floor);
enum kernel_mm_status kernel_mm_mmap_base_initialize(
    struct kernel_mm *mm,
    uint64_t base);

enum kernel_mm_status kernel_mm_vdso_set_address(
    struct kernel_mm *mm,
    uint64_t address);

enum kernel_mm_status kernel_mm_vdso_address(
    const struct kernel_mm *mm,
    uint64_t *address);

/* Implements the raw Linux brk syscall result: success or rejection address. */
enum kernel_mm_status kernel_mm_brk(
    struct kernel_mm *mm,
    uint64_t requested,
    uint64_t *result);

/* Anonymous private demand-zero mappings; length is rounded up to pages. */
enum kernel_mm_status kernel_mm_mmap_anonymous(
    struct kernel_mm *mm,
    uint64_t hint,
    uint64_t length,
    uint32_t permissions,
    uint32_t flags,
    uint64_t *address);

/* Report whether the ordinary eager-lock walk already populated every page
 * of the mapping, so a syscall's explicit population can reuse the work. */
enum kernel_mm_status kernel_mm_mmap_anonymous_population(
    struct kernel_mm *, uint64_t hint, uint64_t length, uint32_t permissions,
    uint32_t flags, uint64_t *address, int *populated);

enum kernel_mm_status kernel_mm_mmap_hugetlb(struct kernel_mm *,
    uint64_t hint, uint64_t length, uint32_t permissions, uint32_t flags,
    int shared, int noreserve, uint64_t *address);
#if defined(BOAROS_ARCH_AARCH64)
/* token_offset is UINT64_MAX when the caller requests a zero-filled stack. */
enum kernel_mm_status kernel_mm_map_shadow_stack(struct kernel_mm *, uint64_t hint,
    uint64_t length, uint64_t token_offset, uint64_t *address);
#endif
enum kernel_mm_status kernel_mm_mmap_hugetlb_file(struct kernel_mm *,
    struct kernel_open_file_description *, uint64_t hint, uint64_t length,
    uint64_t offset, uint32_t permissions, uint32_t flags, int noreserve, uint64_t *address);

/* Side-effect-free validation; success does not reserve the chosen range. */
enum kernel_mm_status kernel_mm_validate_file_private_mapping(
    struct kernel_mm *mm,
    uint64_t hint,
    uint64_t length,
    uint64_t file_offset,
    uint32_t permissions,
    uint32_t flags);

/* Supply references to already allocated pages under the object's mmap
 * admission guard. The virtual area accounts all its bytes to mapping_bytes
 * when supplied. The source keeps the file description and counter alive. */
struct kernel_mm_mapped_object {
    int (*acquire_page)(struct kernel_open_file_description *, uint64_t offset,
        int writable, uint64_t *physical);
    uint64_t *mapping_bytes;
    int may_write;
    int secret;
};

/* The caller retains its own file reference through admission-lock release. */
enum kernel_mm_status kernel_mm_mmap_object_shared(struct kernel_mm *,
    struct kernel_open_file_description *, uint64_t hint, uint64_t length,
    uint64_t offset, uint32_t permissions, uint32_t flags,
    const struct kernel_mm_mapped_object *, uint64_t *address);

/* Success consumes *file; failure leaves the caller's OFD reference intact. */
enum kernel_mm_status kernel_mm_mmap_file_private(
    struct kernel_mm *mm,
    struct kernel_open_file_description **file,
    uint64_t hint,
    uint64_t length,
    uint64_t file_offset,
    uint32_t permissions,
    uint32_t flags,
    uint64_t *address);

/* KERNEL_MM_MAP_SHARED selects an inode-cache backed shared file VMA. */

/* Linux range semantics: munmap tolerates holes; mprotect requires coverage. */
enum kernel_mm_status kernel_mm_munmap(
    struct kernel_mm *mm,
    uint64_t address,
    uint64_t length);

enum kernel_mm_status kernel_mm_mprotect(
    struct kernel_mm *mm,
    uint64_t address,
    uint64_t length,
    uint32_t permissions);

/* READ_IMPLIES_EXEC adds execute only to VMAs which permit it. */
enum kernel_mm_status kernel_mm_mprotect_growdown(struct kernel_mm *,
    uint64_t, uint64_t, uint32_t, int);
enum kernel_mm_status kernel_mm_mprotect_personality(struct kernel_mm *,
    uint64_t address, uint64_t length, uint32_t permissions, int read_implies_exec);

/* Linux msync flags; returns zero or a negative Linux errno. */
int kernel_mm_msync(struct kernel_mm *mm, uint64_t address,
                    uint64_t length, uint32_t flags);

/* Linux mremap flags; zero or negative errno, success writes the new address. */
int kernel_mm_mremap(struct kernel_mm *, uint64_t old_address,
    uint64_t old_length, uint64_t new_length, uint64_t flags,
    uint64_t new_address, uint64_t *result);

/*
 * Resolve one hardware user fault in the MM active on this hart.  access must
 * be exactly one of READ, WRITE, or EXECUTE.  NOT_MAPPED means the access is
 * not resolvable from VMA policy; success makes the new PTE locally visible.
 */
enum kernel_mm_status kernel_mm_resolve_user_fault(
    struct kernel_mm *mm,
    uint64_t virtual_address,
    uint32_t access);

struct kernel_task;
/* The scheduler has validated the running user and supplied its owned MM. */
enum kernel_mm_status kernel_mm_resolve_owned_user_fault(struct kernel_mm *,
    struct kernel_task *, uint64_t virtual_address, uint32_t access);

/* SysV shared memory attach and detach */
struct kernel_shm_segment;
enum kernel_mm_status kernel_mm_shmat(
    struct kernel_mm *mm,
    struct kernel_shm_segment *segment,
    uint64_t hint,
    uint32_t permissions,
    uint32_t flags,
    uint64_t *out_address);

enum kernel_mm_status kernel_mm_shmdt(
    struct kernel_mm *mm,
    uint64_t address);

/* Success consumes one reference; last-reference cleanup can retain VFS owners. */
/* Cleanup workers preserve the initiating task for VMA close accounting. */
enum kernel_mm_status kernel_mm_release_for_task(struct kernel_mm *,const struct kernel_task *);
enum kernel_mm_status kernel_mm_release(struct kernel_mm *mm);
/* Consume a shared owner if another owner remains to run final teardown. */
bool kernel_mm_try_release_shared(struct kernel_mm *);

/* MM句柄owner覆盖此无等待快照；保护页仍占用RSS，高水位跨unmap保留。 */
uint64_t kernel_mm_oom_pages(const struct kernel_mm *);
uint64_t kernel_mm_peak_resident_pages(const struct kernel_mm *mm);
struct kernel_mm_proc_map {
    uint64_t start, end, offset, dump_size;
    uint32_t permissions, flags;
    enum kernel_vma_kind kind;
    enum kernel_vma_role role;
    unsigned shared;
    struct kernel_open_file_description *file;
};
/* Byte counts by mapping. Only smaps requests this tail of the rows
 * allocation, so the ordinary maps and core-dump paths need no page walk. */
struct kernel_mm_proc_smap {
    uint64_t resident, swapped, anonymous, anonymous_huge, lazy_free;
    uint64_t pss, pss_dirty, shared_clean, shared_dirty, private_clean, private_dirty;
    uint32_t maximum_permissions;
};
/* Peers are distinct borrowed address spaces other than the target. Empty
 * slots have a null record. Only smaps needs this snapshot. */
enum kernel_mm_status kernel_mm_proc_maps_snapshot_full(const struct kernel_mm *,
    struct kernel_heap *, struct kernel_mm_proc_map **rows, uint32_t *count,
    struct kernel_mm_proc_smap **details, const struct kernel_mm *peers, size_t slots);
/* Caller owns row storage and each nonnull file reference on success. */
enum kernel_mm_status kernel_mm_proc_maps_snapshot(const struct kernel_mm *,
    struct kernel_heap *, struct kernel_mm_proc_map **rows, uint32_t *count);

#endif
