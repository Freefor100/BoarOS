/* The request backends are isolated here; their own tests exercise real I/O.
 * This checks the production exit caller consumes each stack handle before
 * releasing its scratch registration, including repeated cleanup retries. */
#include "../../kernel/sched/process.c"
#include <assert.h>
#include <stdio.h>

static struct kernel_task owner;
static struct kernel_task_io_buffer scratch;
static unsigned expected, seen, retries;

static void consumed(unsigned bit)
{
    assert((expected & bit) && !(seen & bit));
    if (expected & 16U) assert(owner.io_buffer == &scratch);
    seen |= bit;
}
void kernel_epoll_abort_wait(struct kernel_epoll_wait_request *request)
{ assert(request == owner.epoll_wait_request); consumed(1); owner.epoll_wait_request = 0; }
void kernel_socket_abort_write(struct kernel_socket_write_request *request)
{ assert(request == owner.socket_write_request); consumed(2); owner.socket_write_request = 0; }
void kernel_socket_abort_read(struct kernel_socket_read_request *request)
{ assert(request == owner.socket_read_request); consumed(4); owner.socket_read_request = 0; }
void kernel_tty_abort_request(struct kernel_tty_request *request)
{ assert(request == owner.tty_request); consumed(8); owner.tty_request = 0; }
void kernel_sem_abort(struct kernel_task *task)
{ assert(task == &owner); if (task->sem_request) { consumed(32); task->sem_request = 0; } }
void kernel_socket_call_abort(struct kernel_socket_call *call)
{ assert(call == owner.socket_call); consumed(64); owner.socket_call = 0; }
void kernel_msg_abort(struct kernel_task *task)
{ assert(task == &owner); if (task->msg_request) { consumed(128); task->msg_request = 0; } }
void kernel_fanotify_read_abort(struct kernel_fanotify_read *request)
{ assert((uintptr_t)request == 10 && !owner.fanotify_read); consumed(256); }
int kernel_remote_memory_abort(struct kernel_task *task)
{ assert(task == &owner && !task->remote_memory_request); return 0; }
void kernel_files_abort_flock(struct kernel_task *task)
{ assert(task == &owner && !task->flock_file); }
void kernel_futex_pi_abort(struct kernel_task *task)
{ assert(task == &owner && !task->pi_request); }
void kernel_futex_abort(struct kernel_task *task)
{ assert(task == &owner && !task->futex_request); }
void kernel_posix_cpu_sleep_abort(struct kernel_task *task) { assert(task == &owner); }
void kernel_mqueue_abort(struct kernel_task *task) { assert(task == &owner); }
void kernel_random_erase(void *buffer, size_t size)
{
    assert(buffer == owner.io_scratch_data && size == 32U);
    consumed(16);
}
int kernel_io_uring_abort(struct kernel_task *task)
{
    assert(task == &owner && (uintptr_t)task->io_uring_call == 11U);
    assert(!task->io_buffer && seen == (expected & ~512U));
    if (!retries++) return -KERNEL_EIO;
    task->io_uring_call = NULL;
    seen |= 512U;
    return 0;
}
void kernel_page_cache_put_batch(struct kernel_page_cache *cache,
    struct kernel_page_cache_read_page *pages, size_t count)
{ (void)cache; (void)pages; (void)count; __builtin_trap(); }
enum physical_page_status physical_page_release(struct physical_page_allocator *allocator,
                                                uint64_t address)
{ (void)allocator; (void)address; __builtin_trap(); }

int main(void)
{
    for (expected = 0; expected < 1024; expected++) {
        owner = (struct kernel_task){0};
        scratch = (struct kernel_task_io_buffer){0};
        seen = retries = 0;
        if (expected & 1) owner.epoll_wait_request = (void *)(uintptr_t)1;
        if (expected & 2) owner.socket_write_request = (void *)(uintptr_t)2;
        if (expected & 4) owner.socket_read_request = (void *)(uintptr_t)3;
        if (expected & 8) owner.tty_request = (void *)(uintptr_t)4;
        if (expected & 32) owner.sem_request = (void *)(uintptr_t)7;
        if (expected & 64) owner.socket_call = (void *)(uintptr_t)8;
        if (expected & 128) owner.msg_request = (void *)(uintptr_t)9;
        if (expected & 256) owner.fanotify_read = (void *)(uintptr_t)10;
        if (expected & 512) owner.io_uring_call = (void *)(uintptr_t)11;
        if (expected & 16) {
            owner.io_scratch_data = (void *)(uintptr_t)5;
            owner.io_scratch_physical_address = 4096;
            scratch = (struct kernel_task_io_buffer){.task = &owner,
                .allocator = (void *)(uintptr_t)6, .retained_scratch = 1,
                .physical_address = 4096, .data = owner.io_scratch_data, .wipe_bytes = 32};
            owner.io_buffer = &scratch;
        }
        assert(!!task_has_stack_requests(&owner) == !!expected);
        if (expected & 512) {
            assert(cleanup_task_io_requests(&owner) == -KERNEL_EIO);
            assert(task_has_stack_requests(&owner) && owner.io_uring_call && retries == 1 && !scratch.allocator);
        }
        assert(!cleanup_task_io_requests(&owner));
        assert(!task_has_stack_requests(&owner));
        assert(seen == expected && !owner.io_uring_call);
        assert(!owner.epoll_wait_request && !owner.socket_write_request &&
               !owner.socket_read_request && !owner.tty_request && !owner.io_buffer &&
               !owner.sem_request && !owner.socket_call && !owner.msg_request && !owner.fanotify_read);
        assert(!scratch.allocator);
        assert(!cleanup_task_io_requests(&owner));
        assert(seen == expected);
    }
    puts("PASS task request cleanup: 1024 handle sets, scratch wipe, io_uring retry");
    return 0;
}
