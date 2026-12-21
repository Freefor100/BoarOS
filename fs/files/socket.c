#include <kernel/scheduler.h>
#include "private.h"

#include <kernel/errno.h>
#include <kernel/open_file.h>
#include <kernel/socket.h>
#include <kernel/socket_call.h>
#include <kernel/time.h>
#include <kernel/uaccess.h>

#include <stdint.h>

#define LINUX_SOCK_NONBLOCK 00004000U
#define LINUX_SOCK_CLOEXEC 02000000U
#define LINUX_O_RDWR 2U

int kernel_files_receive_fd(struct kernel_files *files, struct kernel_mm *mm,
    uint64_t user_fd, unsigned fd_flags,
    struct kernel_open_file_description **owner, struct kernel_socket_call *call)
{
    if (!kernel_files_is_live(files) || !mm || !owner || !*owner ||
        (fd_flags & ~KERNEL_FILES_FD_CLOEXEC)) return -KERNEL_EINVAL;
    uint32_t fd;
    int result;
    if (kernel_files_find_free_fd(files, &fd, &result) != KERNEL_FILES_STATUS_OK)
        __builtin_trap();
    if (result) return result;
    struct kernel_files_fd_reservation reservation
        __attribute__((cleanup(kernel_files_cancel_reservation))) = {files, fd};
    if (call) {
        if (call->fd_reserved || call->files != files) __builtin_trap();
        call->reserved_fd = fd;
        call->fd_reserved = 1;
    }
    int32_t number = (int32_t)fd;
    size_t copied = 0;
    if (kernel_copy_to_user(mm, user_fd, &number, sizeof(number), &copied) !=
            KERNEL_UACCESS_STATUS_OK || copied != sizeof(number)) {
        kernel_files_cancel_reservation(&reservation);
        if (call) call->fd_reserved = 0;
        return -KERNEL_EFAULT;
    }
    /* copyout may fault or sleep while the reservation and OFD owner stay held. */
    if (kernel_files_install_shared_acquired_at(files, fd, fd_flags, owner) !=
            KERNEL_FILES_STATUS_OK) __builtin_trap();
    reservation.files = 0;
    if (call) call->fd_reserved = 0;
    return 0;
}

static enum kernel_files_status install_socket(
    struct kernel_files *files, struct kernel_open_file_description **ofd,
    uint32_t fd, uint32_t flags,
    int (*copy_peer)(void *context, const struct kernel_socket_address *address),
    void *context, int64_t *linux_result)
{
    struct kernel_socket *socket = kernel_open_file_socket(*ofd);
    if (!socket) __builtin_trap();
    if (copy_peer) {
        struct kernel_socket_address peer_address
            __attribute__((cleanup(kernel_socket_address_release))) = {0};
        int result = kernel_socket_getpeer(socket, &peer_address);
        if (!result) result = copy_peer(context, &peer_address);
        if (result != 0) {
            if (kernel_files_release_uninstalled_description(files, ofd) !=
                    KERNEL_FILES_STATUS_OK)
                __builtin_trap();
            *linux_result = result;
            return KERNEL_FILES_STATUS_OK;
        }
    }
    /* The OFD must exist before touching user output, and publication must wait
     * for copyout so failure never closes a descriptor another task reused. */
    if (kernel_files_install_new_owned_at(files, fd,
        (flags & LINUX_SOCK_CLOEXEC) != 0U ? KERNEL_FILES_FD_CLOEXEC : 0U,
        ofd) != KERNEL_FILES_STATUS_OK) {
        if (kernel_open_file_release(ofd) != KERNEL_OPEN_FILE_STATUS_OK)
            __builtin_trap();
        return KERNEL_FILES_STATUS_STATE;
    }
    *linux_result = fd;
    return KERNEL_FILES_STATUS_OK;
}

enum kernel_files_status kernel_files_socket_create(
    struct kernel_files *files, int family, int type, int protocol, uint32_t flags,
    int64_t *linux_result)
{
    /* Unpublished endpoints have no shared protocol state. The protocol
     * scope selects its execution CPU when installing the control block. */
    struct kernel_socket *socket = 0;
    uint32_t fd;
    int find_result = 0;
    int result;
    enum kernel_files_status status;
    if (!kernel_files_is_live(files) || linux_result == 0)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    status = kernel_files_find_free_fd(files, &fd, &find_result);
    if (status != KERNEL_FILES_STATUS_OK) return status;
    if (find_result != 0) {
        *linux_result = find_result;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_files_fd_reservation reservation __attribute__((cleanup(kernel_files_cancel_reservation)))={files,fd};
    result = kernel_socket_create(files->heap, family, type, protocol, &socket);
    if (result != 0) {
        *linux_result = result;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_open_file_description *ofd = 0;
    enum kernel_open_file_status open_status = kernel_open_file_create_socket(
        files->heap, socket, LINUX_O_RDWR | (flags & LINUX_SOCK_NONBLOCK), &ofd);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        kernel_socket_destroy(socket);
        if (open_status != KERNEL_OPEN_FILE_STATUS_NO_MEMORY)
            return KERNEL_FILES_STATUS_STATE;
        *linux_result = -KERNEL_ENOMEM;
        return KERNEL_FILES_STATUS_OK;
    }
    status=install_socket(files,&ofd,fd,flags,0,0,linux_result);
    if (!status && *linux_result>=0) reservation.files=0;
    return status;
}

enum kernel_files_status kernel_files_socket_accept_owned(
    struct kernel_files *files, struct kernel_open_file_description *listener,
    uint32_t flags, int force_nonblock,
    int (*copy_peer)(void *context, const struct kernel_socket_address *address),
    void *context,
    int64_t *linux_result)
{
    struct kernel_socket *accepted = 0;
    uint32_t fd;
    int find_result = 0;
    int result;
    enum kernel_files_status status;
    if (!kernel_files_is_live(files) || listener == 0 || linux_result == 0)
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    status = kernel_files_find_free_fd(files, &fd, &find_result);
    if (status != KERNEL_FILES_STATUS_OK) return status;
    if (find_result != 0) {
        *linux_result = find_result;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_files_fd_reservation reservation __attribute__((cleanup(kernel_files_cancel_reservation)))={files,fd};
    struct kernel_socket *socket = kernel_open_file_socket(listener);
    result = kernel_socket_accept_check(socket);
    if (result) {
        *linux_result = result;
        return KERNEL_FILES_STATUS_OK;
    }
    /* accept出队会转移并消耗pending child，之后不能再因OFD分配失败丢连接。 */
    struct kernel_open_file_description *ofd = 0;
    enum kernel_open_file_status open_status = kernel_open_file_create_socket(
        files->heap, 0, LINUX_O_RDWR | (flags & LINUX_SOCK_NONBLOCK), &ofd);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        if (open_status != KERNEL_OPEN_FILE_STATUS_NO_MEMORY)
            return KERNEL_FILES_STATUS_STATE;
        *linux_result = -KERNEL_ENOMEM;
        return KERNEL_FILES_STATUS_OK;
    }
    uint32_t wait_flags = (force_nonblock || (kernel_open_file_flags(listener) & LINUX_SOCK_NONBLOCK))
        ? KERNEL_SOCKET_MSG_DONTWAIT : 0;
    /* A nonblocking probe can finish under the listener lock on this CPU.
     * Preserve descriptor and allocation errors before the readiness test. */
    KERNEL_SERVICE_SCOPE_IF(service, !wait_flags || !kernel_socket_is_tcp(socket));
    uint64_t target = 0;
    uint64_t timeout = wait_flags ? 0 : kernel_socket_receive_timeout(socket);
    if (timeout) {
        uint64_t now = kernel_time_monotonic_ns();
        target = UINT64_MAX - now < timeout ? UINT64_MAX : now + timeout;
    }
    for (;;) {
        result = kernel_socket_wait_ready(socket, KERNEL_POLLIN, target, wait_flags);
        if (result) break;
        result = kernel_socket_accept(socket, &accepted, ofd);
        if (result != -KERNEL_EAGAIN || wait_flags) break;
        /* Another acceptor may consume readiness; keep this call's deadline. */
        if (target && kernel_time_monotonic_ns() >= target) break;
    }
    if (result != 0) {
        if (kernel_files_release_uninstalled_description(files, &ofd) !=
                KERNEL_FILES_STATUS_OK)
            __builtin_trap();
        *linux_result = result;
        return KERNEL_FILES_STATUS_OK;
    }
    kernel_open_file_take_socket(ofd, &accepted);
    status=install_socket(files,&ofd,fd,flags,copy_peer,context,linux_result);
    if (!status && *linux_result>=0) reservation.files=0;
    return status;
}

enum kernel_files_status kernel_files_socket_accept(
    struct kernel_files *files, struct kernel_open_file_description *listener,
    uint32_t flags,
    int (*copy_peer)(void *context, const struct kernel_socket_address *address),
    void *context, int64_t *linux_result)
{
    return kernel_files_socket_accept_owned(files, listener, flags, 0, copy_peer,
        context, linux_result);
}

enum kernel_files_status kernel_files_socketpair_create(
    struct kernel_files *files,
    struct kernel_mm *mm,
    int type,
    uint32_t flags,
    int creation_error,
    uint64_t user_sv,
    int64_t *linux_result)
{
    KERNEL_SERVICE_SCOPE(service);
    struct kernel_socket *sock0 = 0;
    struct kernel_socket *sock1 = 0;
    struct kernel_open_file_description *ofd0 = 0;
    struct kernel_open_file_description *ofd1 = 0;
    uint32_t fd0 = 0U;
    uint32_t fd1 = 0U;
    uint32_t fd_flags;
    int32_t pair[2];
    int64_t find_result = 0;
    size_t copied = 0U;
    int res;
    enum kernel_open_file_status open_status;
    enum kernel_files_status status;

    if (!kernel_files_is_live(files) || mm == 0 || linux_result == 0) {
        return KERNEL_FILES_STATUS_INVALID_ARGUMENT;
    }
    /* Linux reserves both descriptors and writes their numbers before the
     * protocol's create method runs. A later error leaves the output prefix
     * visible, while reservations are always returned without installing FDs. */
    status = kernel_files_find_two_free_fds(files, &fd0, &fd1, &find_result);
    if (status != KERNEL_FILES_STATUS_OK) return status;
    if (find_result) {
        *linux_result = find_result;
        return KERNEL_FILES_STATUS_OK;
    }
    struct kernel_files_fd_reservation first __attribute__((cleanup(kernel_files_cancel_reservation)))={files,fd0};
    struct kernel_files_fd_reservation second __attribute__((cleanup(kernel_files_cancel_reservation)))={files,fd1};
    pair[0] = (int32_t)fd0;
    pair[1] = (int32_t)fd1;
    for (unsigned i = 0; i < 2; ++i) {
        if (kernel_copy_to_user(mm, user_sv + i * sizeof(pair[0]), &pair[i],
                sizeof(pair[0]), &copied) != KERNEL_UACCESS_STATUS_OK ||
            copied != sizeof(pair[0])) {
            *linux_result = -KERNEL_EFAULT;
            return KERNEL_FILES_STATUS_OK;
        }
    }
    if (creation_error) {
        *linux_result = creation_error;
        return KERNEL_FILES_STATUS_OK;
    }

    res = kernel_socket_pair(files->heap, type, &sock0, &sock1);
    if (res != 0) {
        *linux_result = res;
        return KERNEL_FILES_STATUS_OK;
    }

    open_status = kernel_open_file_create_socket(
        files->heap, sock0, LINUX_O_RDWR | (flags & LINUX_SOCK_NONBLOCK), &ofd0);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        kernel_socket_destroy(sock1);
        kernel_socket_destroy(sock0);
        *linux_result = open_status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                            ? -KERNEL_ENOMEM
                            : -KERNEL_EIO;
        return KERNEL_FILES_STATUS_OK;
    }

    open_status = kernel_open_file_create_socket(
        files->heap, sock1, LINUX_O_RDWR | (flags & LINUX_SOCK_NONBLOCK), &ofd1);
    if (open_status != KERNEL_OPEN_FILE_STATUS_OK) {
        (void)kernel_files_release_uninstalled_description(files, &ofd0);
        kernel_socket_destroy(sock1);
        *linux_result = open_status == KERNEL_OPEN_FILE_STATUS_NO_MEMORY
                            ? -KERNEL_ENOMEM
                            : -KERNEL_EIO;
        return KERNEL_FILES_STATUS_OK;
    }

    fd_flags = (flags & LINUX_SOCK_CLOEXEC) != 0U ? KERNEL_FILES_FD_CLOEXEC : 0U;
    status=kernel_files_install_pair_reserved(&first,&second,fd_flags,&ofd0,&ofd1);
    if (status) __builtin_trap();

    *linux_result = 0;
    return KERNEL_FILES_STATUS_OK;
}
