/* tmpfs文件模型未开放的磁盘/设备/进程业务；意外进入即失败。
 * 不替代VFS、OFD、tmpfs、对象、登记或MM实现。 */
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <kernel/cpu.h>
uint64_t kernel_time_realtime_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_REALTIME, &now)) abort();
    return (uint64_t)now.tv_sec * 1000000000U + now.tv_nsec;
}
void kernel_console_putc(char c) { fputc(c, stderr); }
void mm_file_unavailable(void) { fputs("excluded disk/device/process business reached\n", stderr); abort(); }
__attribute__((weak)) uint64_t kernel_task_current_stack_limit(void) { return UINT64_MAX; }
#include <kernel/rlimit.h>
__attribute__((weak)) void kernel_task_current_memory_limits(struct kernel_memory_limits *out)
{ *out = (struct kernel_memory_limits){UINT64_MAX, UINT64_MAX, UINT64_MAX}; }
#define EXCLUDED(name) void name(void) { mm_file_unavailable(); }
EXCLUDED(kernel_shm_attachment_close)
EXCLUDED(kernel_shm_attachment_close_for_task)
EXCLUDED(kernel_shm_attachment_open)
EXCLUDED(kernel_shm_attachment_acquire)
EXCLUDED(kernel_shm_attachment_create)
EXCLUDED(kernel_aio_ring_move)
struct kernel_shm_attachment;
void kernel_shm_attachment_release(struct kernel_shm_attachment **owner)
{ if (owner && *owner) mm_file_unavailable(); }
#ifndef MM_TEST_ELF_SOURCE
EXCLUDED(kernel_elf64_source_release)
EXCLUDED(kernel_elf64_source_acquire)
EXCLUDED(kernel_elf64_source_page)
EXCLUDED(kernel_elf64_source_acquire_ready)
EXCLUDED(kernel_elf64_source_file)
EXCLUDED(kernel_elf64_source_run_count)
EXCLUDED(kernel_elf64_source_run_at)
#endif
#if BOAROS_MAX_CPUS == 1
EXCLUDED(kernel_task_mm_borrow)
#endif
#ifndef MM_TEST_EPOLL
EXCLUDED(kernel_epoll_notify_file_release)
EXCLUDED(kernel_epoll_destroy)
#endif
EXCLUDED(kernel_socket_destroy)
EXCLUDED(kernel_socket_family)
EXCLUDED(kernel_socket_packet_ring_mmap_begin)
EXCLUDED(kernel_socket_packet_ring_mmap_page)
EXCLUDED(kernel_io_uring_mmap_begin)
EXCLUDED(kernel_io_uring_mmap_page)
EXCLUDED(kernel_socket_is_unix)
EXCLUDED(kernel_socket_rights_changed)
EXCLUDED(kernel_pidfd_close)
EXCLUDED(kernel_pipe_release_endpoint)
EXCLUDED(kernel_pipe_destroy)
struct kernel_mm_pagemap;
__attribute__((weak)) void kernel_mm_pagemap_put(struct kernel_mm_pagemap *view)
{ (void)view; mm_file_unavailable(); }
/* Direct-write/fallocate code is linked by shared VFS routines, but this
 * tmpfs-only fixture never owns a disk cache. Reject accidental entry. */
struct kernel_page_cache;
struct kernel_page_cache_disposal;
void kernel_page_cache_dispose(struct kernel_page_cache_disposal *batch)
{ (void)batch; mm_file_unavailable(); }
__attribute__((weak)) void kernel_task_account_read(uint64_t bytes)
{ (void)bytes; mm_file_unavailable(); }
struct kernel_vfs_node;
void kernel_page_cache_invalidate_range(struct kernel_page_cache *cache,
    struct kernel_vfs_node *node,uint64_t start,uint64_t end)
{
    (void)cache;(void)node;(void)start;(void)end;
    mm_file_unavailable();
}
EXCLUDED(kernel_page_cache_truncate)
EXCLUDED(kernel_page_cache_cold)
EXCLUDED(kernel_page_cache_dontneed)
#if BOAROS_USER_SMP
EXCLUDED(kernel_page_cache_readahead)
#endif
EXCLUDED(kernel_page_cache_writeback_range_borrowing)
EXCLUDED(kernel_page_cache_get)
EXCLUDED(kernel_page_cache_get_for_fault)
EXCLUDED(kernel_page_cache_get_batch)
EXCLUDED(kernel_page_cache_lookup)
EXCLUDED(kernel_page_cache_lookup_ready)
EXCLUDED(kernel_page_cache_acquire_ready)
EXCLUDED(kernel_page_cache_resident)
EXCLUDED(kernel_page_cache_alias_attach)
EXCLUDED(kernel_page_cache_alias_detach)
EXCLUDED(kernel_page_cache_alias_attach_window)
struct kernel_page_cache_alias;
void kernel_page_cache_alias_detach_batch(struct kernel_page_cache_alias **aliases,unsigned count)
{
    (void)aliases;
    if (count) mm_file_unavailable();
}
EXCLUDED(kernel_page_cache_alias_clone)
EXCLUDED(kernel_page_cache_alias_mark_dirty)
EXCLUDED(kernel_page_cache_alias_drain)
EXCLUDED(kernel_page_cache_alias_write_begin)
EXCLUDED(kernel_page_cache_write_end)
EXCLUDED(kernel_page_cache_wait_writable)
EXCLUDED(kernel_page_cache_alias_hold)
EXCLUDED(kernel_page_cache_alias_put)
EXCLUDED(kernel_page_cache_retry_alias)

EXCLUDED(kernel_page_cache_write_source)
EXCLUDED(kernel_page_cache_try_write_resident)
EXCLUDED(kernel_page_cache_notify_dirty_node)
void kernel_task_account_write(uint64_t bytes)
{ (void)bytes; mm_file_unavailable(); }

EXCLUDED(kernel_page_cache_resize_prepare)
EXCLUDED(kernel_page_cache_resize_finish)

/* An empty tmpfs copy-up can sync metadata without a disk page cache. */
struct kernel_page_cache;
int kernel_page_cache_needs_cpu0(const struct kernel_page_cache *cache)
{
    if (cache) mm_file_unavailable();
    return 0;
}
EXCLUDED(kernel_page_cache_run_cpu0)

EXCLUDED(kernel_page_cache_prepare_mapping_write)
EXCLUDED(kernel_page_cache_try_map_overwrite)
/* This MM fixture never constructs eventfds; an accidental close is a failure. */
void kernel_event_fd_close(void *context) { (void)context; mm_file_unavailable(); }
EXCLUDED(kernel_page_cache_cancel_readahead)
EXCLUDED(kernel_page_cache_accept_mapping_write)
EXCLUDED(kernel_page_cache_finish_mapping_write)
EXCLUDED(kernel_page_cache_writeback)
EXCLUDED(kernel_page_cache_pin_dirty_nodes)
#ifndef MM_TEST_BPF
EXCLUDED(kernel_bpf_mmap_page)
#endif

EXCLUDED(kernel_page_cache_read_data)
#ifndef MM_TEST_BPF
EXCLUDED(kernel_bpf_mmap_begin)
#endif
