/* 未开放消费者只可拒绝；真正触达即abort，不能返回成功替代业务。socket的
 * NULL类型查询链接生产net/socket.c，普通文件走其真实false分支。 */
#include <stdlib.h>
#include <stdio.h>
#define EXCLUDED(name) void __wrap_##name(void) { fputs("unopened file I/O consumer: " #name "\n",stderr); abort(); }
EXCLUDED(kernel_socket_destroy)
EXCLUDED(kernel_socket_pair)
EXCLUDED(kernel_socket_create)
EXCLUDED(kernel_socket_accept)
EXCLUDED(kernel_network_send_frame)
EXCLUDED(kernel_network_virtio_rx_owned)
EXCLUDED(kernel_network_virtio_rx_release_owned)
EXCLUDED(kernel_cgroup_get)
EXCLUDED(kernel_cgroup_put)
#if BOAROS_USER_SMP
EXCLUDED(kernel_network_virtio_rx_release_owned_quiet)
#endif
EXCLUDED(kernel_socket_copy_read)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_socket_try_recv_dgram)
EXCLUDED(kernel_socket_read_user)
EXCLUDED(kernel_socket_abort_read)
EXCLUDED(kernel_socket_wait_ready)
EXCLUDED(kernel_socket_wait_read)
#endif
EXCLUDED(kernel_socket_discard_receive)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_socket_finish_read)
#endif
EXCLUDED(kernel_socket_poll)
EXCLUDED(kernel_socket_poll_mask)
EXCLUDED(kernel_socket_read_info)
EXCLUDED(kernel_socket_receive_ready)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_socket_receive_timeout)
EXCLUDED(kernel_socket_reserve_read)
EXCLUDED(kernel_socket_send_timeout)
#endif
EXCLUDED(kernel_socket_stream_begin)
EXCLUDED(kernel_socket_stream_begin_reserve)
EXCLUDED(kernel_socket_stream_commit)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_socket_stream_commitv)
#endif
EXCLUDED(kernel_socket_stream_finish)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_socket_stream_reserve)
#endif
EXCLUDED(kernel_socket_unix_wait_error)
EXCLUDED(kernel_socket_wait_queue)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_socket_write_unix)
#endif
EXCLUDED(kernel_socket_write_datagram)
EXCLUDED(kernel_socket_write_packet_buffer)
#ifndef TCP_IO_CASES
EXCLUDED(kernel_signal_send_task)
#endif
EXCLUDED(kernel_signal_note_syscall_restart)
EXCLUDED(kernel_signal_clear_syscall_restart)
EXCLUDED(kernel_signal_send_file_limit)
EXCLUDED(kernel_signal_note_futex_timed_restart)
/* The futex cases in this fixture wait without a timeout. */
EXCLUDED(kernel_task_timerslack_get)
EXCLUDED(kernel_time_slack_deadline)
/* This fixture exercises ordinary/robust futex cleanup, not PI owners. */
EXCLUDED(scheduler_task_get_locked)
EXCLUDED(scheduler_task_put)
EXCLUDED(scheduler_task_lookup_locked)
EXCLUDED(scheduler_task_lookup_in_locked)
/* This fixture has no PID namespaces. Their ioctls run in nsfs_pid. */
EXCLUDED(kernel_pidns_parent)
EXCLUDED(kernel_pidns_translate)
/* Message-credential ownership is exercised by the UNIX control fixture. */
EXCLUDED(kernel_task_identity_get)
EXCLUDED(kernel_task_identity_get_user)
EXCLUDED(kernel_task_identity_user_number)
EXCLUDED(exited_append_locked)
EXCLUDED(kernel_task_lock_owner_user_number)
EXCLUDED(kernel_task_identity_retain)
EXCLUDED(kernel_task_identity_put)
EXCLUDED(kernel_signal_sigio)
EXCLUDED(kernel_socket_async_source)
EXCLUDED(kernel_pid_get)
EXCLUDED(kernel_time_boot_realtime_offset)
EXCLUDED(kernel_signal_has_pending)
EXCLUDED(kernel_char_device_lookup)
EXCLUDED(kernel_char_device_open)

EXCLUDED(kernel_signal_fd_read)
EXCLUDED(kernel_event_fd_io)
EXCLUDED(kernel_event_fd_poll)
EXCLUDED(kernel_event_fd_close)

/* No BPF program is attached by this ordinary I/O fixture. */
EXCLUDED(kernel_bpf_program_get)
EXCLUDED(kernel_bpf_program_put)
EXCLUDED(kernel_bpf_filter)
