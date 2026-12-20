/* 匿名MM模型链接真实memory_object，不执行文件/SysV或进程业务。意外进入时立即失败，
 * 这些入口不是成功存根，也不作为对应子系统的验收证据。 */
#include <stdint.h>
struct kernel_task;
void mm_test_unavailable(void);
__attribute__((weak)) uint64_t kernel_task_current_stack_limit(void) { return UINT64_MAX; }
#include <kernel/rlimit.h>
__attribute__((weak)) void kernel_task_current_memory_limits(struct kernel_memory_limits *out)
{ *out = (struct kernel_memory_limits){UINT64_MAX, UINT64_MAX, UINT64_MAX}; }
#define EXCLUDED(name) void name(void) { mm_test_unavailable(); }
#ifndef MM_TEST_SYSV_SHM
EXCLUDED(kernel_shm_attachment_close)
EXCLUDED(kernel_shm_attachment_close_for_task)
EXCLUDED(kernel_shm_attachment_open)
#endif
EXCLUDED(kernel_elf64_source_release)
EXCLUDED(kernel_elf64_source_acquire)
EXCLUDED(kernel_elf64_source_page)
EXCLUDED(kernel_elf64_source_acquire_ready)
EXCLUDED(kernel_open_file_node)
EXCLUDED(kernel_file_mapping_unregister)
EXCLUDED(kernel_open_file_release)
EXCLUDED(kernel_page_cache_alias_detach)
EXCLUDED(kernel_page_cache_alias_detach_batch)
EXCLUDED(kernel_page_cache_alias_attach_window)
#if !defined(BOAROS_MAX_CPUS) || BOAROS_MAX_CPUS == 1
EXCLUDED(kernel_task_mm_borrow)
#endif
#if !BOAROS_USER_SMP
uint64_t kernel_task_read_bytes(const struct kernel_task *task)
{ (void)task;mm_test_unavailable();__builtin_unreachable(); }
void kernel_task_account_fault(struct kernel_task *task,int major)
{ (void)task;(void)major;mm_test_unavailable(); }
#endif
EXCLUDED(kernel_vfs_node_lock)
EXCLUDED(kernel_vfs_node_try_read)
EXCLUDED(kernel_vfs_node_attributes)
EXCLUDED(kernel_vfs_node_size)
EXCLUDED(kernel_vfs_node_hugetlb)
EXCLUDED(kernel_vfs_hugetlb_grow)
EXCLUDED(kernel_vfs_node_shared_write_counter)
EXCLUDED(kernel_open_file_writable)
EXCLUDED(kernel_open_file_size)
EXCLUDED(kernel_open_file_memory_backed)
EXCLUDED(kernel_open_file_get_page_for_fault)
EXCLUDED(kernel_open_file_memory_modified)
EXCLUDED(kernel_open_file_discard_new_page)
EXCLUDED(kernel_open_file_get_page)
EXCLUDED(kernel_open_file_lookup_page)
EXCLUDED(kernel_open_file_pread)
EXCLUDED(kernel_open_file_alias_attach)
EXCLUDED(kernel_page_cache_alias_mark_dirty)
EXCLUDED(kernel_open_file_acquire)
EXCLUDED(kernel_page_cache_alias_clone)
EXCLUDED(kernel_file_mapping_register)
EXCLUDED(kernel_open_file_sync_range)
EXCLUDED(kernel_open_file_fallocate)
EXCLUDED(kernel_open_file_prepare_memory_page)
EXCLUDED(kernel_open_file_finish_memory_page)
EXCLUDED(kernel_file_mapping_epoch)
EXCLUDED(kernel_file_mapping_wait)
EXCLUDED(kernel_file_mapping_stop)
EXCLUDED(kernel_file_mapping_drain)
EXCLUDED(kernel_tmpfs_check_domain)
#ifndef MM_TEST_SYSV_SHM
EXCLUDED(kernel_shm_attachment_acquire)
EXCLUDED(kernel_shm_attachment_create)
struct kernel_shm_attachment;
void kernel_shm_attachment_release(struct kernel_shm_attachment **owner)
{ if (owner && *owner) mm_test_unavailable(); }
#endif

EXCLUDED(kernel_file_mapping_prepare)

EXCLUDED(kernel_open_file_vfs_borrow)
EXCLUDED(kernel_open_file_mapping_noexec)
EXCLUDED(kernel_open_file_page_cache)
EXCLUDED(kernel_open_file_prepare_mapping_page)
EXCLUDED(kernel_open_file_try_prepare_disk_mapping_page)
EXCLUDED(kernel_open_file_finish_mapping_page)
EXCLUDED(kernel_open_file_check_mapping_domain)
EXCLUDED(kernel_page_cache_alias_drain)
EXCLUDED(kernel_page_cache_alias_write_begin)
EXCLUDED(kernel_page_cache_write_end)
EXCLUDED(kernel_page_cache_wait_writable)
EXCLUDED(kernel_page_cache_alias_hold)
EXCLUDED(kernel_page_cache_alias_put)
EXCLUDED(kernel_page_cache_retry_alias)

EXCLUDED(kernel_page_cache_prepare_mapping_write)
EXCLUDED(kernel_page_cache_try_map_overwrite)

EXCLUDED(kernel_elf64_source_file)
EXCLUDED(kernel_elf64_source_run_count)
EXCLUDED(kernel_elf64_source_run_at)
EXCLUDED(kernel_vfs_file_mincore_allowed)
EXCLUDED(kernel_vfs_file_memory)
EXCLUDED(kernel_page_cache_resident)
EXCLUDED(kernel_page_cache_lookup)
EXCLUDED(kernel_page_cache_dontneed)
#if BOAROS_USER_SMP
EXCLUDED(kernel_page_cache_readahead)
#endif
EXCLUDED(kernel_page_cache_lookup_ready)
EXCLUDED(kernel_page_cache_acquire_ready)
EXCLUDED(kernel_open_file_speculative_read_allowed)

EXCLUDED(kernel_page_cache_accept_mapping_write)
EXCLUDED(kernel_page_cache_finish_mapping_write)
EXCLUDED(kernel_bpf_mmap_page)
EXCLUDED(kernel_open_file_kind)
EXCLUDED(kernel_aio_ring_move)
