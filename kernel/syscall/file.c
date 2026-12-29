#include <kernel/credentials.h>
#include <kernel/namespace.h>
#include "private.h"

#include <kernel/accounting.h>
#include <kernel/errno.h>
#include <kernel/files.h>
#include <kernel/fs_context.h>
#include <kernel/open_file.h>
#include <kernel/scheduler.h>
#include <kernel/task.h>
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
#include <kernel/syscall_fast.h>
#endif
#include <kernel/tmpfs.h>
#include <kernel/socket.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

#include <stddef.h>
#include <stdint.h>



enum kernel_syscall_status syscall_handle_memfd_create(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    uint32_t flags=(uint32_t)request->arguments[1];
    uint32_t known=KERNEL_MFD_CLOEXEC | KERNEL_MFD_ALLOW_SEALING |
        KERNEL_MFD_HUGETLB | KERNEL_MFD_NOEXEC_SEAL | KERNEL_MFD_EXEC;
    if (flags&KERNEL_MFD_HUGETLB) known|=UINT32_C(0xfc000000);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if ((flags&~known) || (flags&KERNEL_MFD_EXEC && flags&KERNEL_MFD_NOEXEC_SEAL)) {
        decoded->value=-KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    struct kernel_mm *mm;
    struct kernel_files *files;
    if (kernel_task_mm_borrow_mutable(caller,&mm) || kernel_task_files_borrow(caller,&files))
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    char name[6+KERNEL_MEMFD_NAME_MAX+1]={'m','e','m','f','d',':'};
    size_t length;
    enum kernel_uaccess_status copied=kernel_copy_string_from_user(mm,name+6,
        request->arguments[0],KERNEL_MEMFD_NAME_MAX+1,&length);
    if (copied) decoded->value=copied==KERNEL_UACCESS_STATUS_TOO_LONG ? -KERNEL_EINVAL : -KERNEL_EFAULT;
    else if (kernel_files_memfd(files,name,flags,&decoded->value)) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_umask(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    const struct kernel_fs_context *fs;
    uint32_t previous;
    if (kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_fs_context_exchange_umask(fs, (uint32_t)request->arguments[0],
                                         &previous) != 0) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = previous;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_chmod(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int by_fd)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status;
    if (by_fd) {
        status = kernel_files_fchmod(files, (int32_t)request->arguments[0],
                    (uint32_t)request->arguments[1], &value);
    } else {
        if (kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
            kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        status = kernel_files_fchmodat2(files, fs, mm,
                    (int32_t)request->arguments[0], request->arguments[1],
                    (uint32_t)request->arguments[2],
                    request->number==452U?(uint32_t)request->arguments[3]:0, &value);
    }
    if (status != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_chown(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int by_fd)
{
    const struct kernel_credentials *cred=kernel_credentials_current();
    uint32_t uid=(uint32_t)request->arguments[by_fd?1:2],gid=(uint32_t)request->arguments[by_fd?2:3];
    if (cred->user_namespace) {
        uint32_t user=kernel_userns_id_down(cred->user_namespace,0,uid,1);
        uint32_t group=kernel_userns_id_down(cred->user_namespace,1,gid,1);
        if ((uid!=UINT32_MAX && user==UINT32_MAX)||(gid!=UINT32_MAX && group==UINT32_MAX)) {
            decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
            decoded->value=-KERNEL_EINVAL;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        uid=user;gid=group;
    }
    struct kernel_files *files;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    int64_t value;
    enum kernel_files_status status;
    if (by_fd) status = kernel_files_fchown(files, (int32_t)request->arguments[0],uid,gid,&value);
    else {
        const struct kernel_fs_context *fs;
        struct kernel_mm *mm;
        if (kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
            kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        status = kernel_files_fchownat(files, fs, mm, (int32_t)request->arguments[0],
            request->arguments[1], uid,gid,(uint32_t)request->arguments[4], &value);
    }
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

static inline int copy_sized_argument(struct kernel_mm *mm,uint64_t user,uint64_t size,
                                     void *arg,size_t known)
{
    if (size < known) return -KERNEL_EINVAL;
    if (size > BOAROS_PAGE_SIZE) return -KERNEL_E2BIG;
    if (user > UINT64_MAX-size) return -KERNEL_EFAULT;
    /* Linux's copy_struct_from_user checks future extension bytes first. */
    int error=kernel_user_check_zero_tail(mm,user,known,size);
    if (error) return error;
    size_t copied;
    return kernel_copy_from_user(mm,arg,user,known,&copied)==KERNEL_UACCESS_STATUS_OK
        ? 0 : -KERNEL_EFAULT;
}

int syscall_copy_open_how(struct kernel_mm *mm,uint64_t user,uint64_t size,
                         uint64_t how[3])
{ return copy_sized_argument(mm,user,size,how,3U*sizeof(*how)); }

enum kernel_syscall_status syscall_handle_file_handle(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded, int open)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    enum kernel_task_status status = kernel_task_files_borrow(caller, &files);
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->value = -KERNEL_ENODEV;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    const uint64_t *args = request->arguments;
    decoded->value = open ? kernel_files_open_by_handle(files, fs, mm, (int32_t)args[0], args[1], (uint32_t)args[2]) :
        kernel_files_name_to_handle(files, fs, mm, (int32_t)args[0], args[1], args[2], args[3], (uint32_t)args[4]);
    return KERNEL_SYSCALL_STATUS_OK;
}

static inline enum kernel_syscall_status openat_args(
    struct kernel_task *caller,
    const uint64_t args[4],
    struct kernel_syscall_result *decoded, int strict)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status=kernel_task_file_path_borrow(caller,&files,&fs,&mm,true);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value=-KERNEL_ENODEV;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status!=KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status=KERNEL_FILES_STATUS_OK;
    if (strict) {
        uint64_t how[3];
        linux_result=syscall_copy_open_how(mm,args[2],args[3],how);
        if (!linux_result) status=kernel_files_openat2(files,fs,mm,(int32_t)args[0],
            args[1],how[0],how[1],how[2],&linux_result);
    } else status=kernel_files_openat(files,fs,mm,(int32_t)args[0],
        args[1],args[2],args[3],&linux_result);
    if (status!=KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value=linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_openat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int strict)
{
    return openat_args(caller,request->arguments,decoded,strict);
}

enum kernel_syscall_status syscall_handle_mkdirat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK ||
        kernel_files_mkdirat(files,
                             fs,
                             mm,
                             (int32_t)request->arguments[0],
                             request->arguments[1],
                             (uint32_t)request->arguments[2],
                             &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_mknodat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK ||
        kernel_files_mknodat(files,
                             fs,
                             mm,
                             (int32_t)request->arguments[0],
                             request->arguments[1],
                             (uint32_t)request->arguments[2],
                             (uint32_t)request->arguments[3],
                             &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_unlinkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK ||
        kernel_files_unlinkat(files,
                              fs,
                              mm,
                              (int32_t)request->arguments[0],
                              request->arguments[1],
                              (uint32_t)request->arguments[2],
                              &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_symlinkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK ||
        kernel_files_symlinkat(files, fs, mm, request->arguments[0],
                               (int32_t)request->arguments[1],
                               request->arguments[2],
                               &linux_result) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_readlinkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_file_path_borrow(caller,&files,&fs,&mm,false);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_readlinkat(files, fs, mm,
                                (int32_t)request->arguments[0],
                                request->arguments[1],
                                request->arguments[2],
                                (int32_t)request->arguments[3],
                                &linux_result) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_truncate(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if ((int64_t)request->arguments[1] < 0) {
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t result;
    if (kernel_task_files_borrow(caller, &files) != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK ||
        kernel_files_truncate(files, fs, mm, request->arguments[0],
            (int64_t)request->arguments[1], &result) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->value = result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_fallocate(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    struct kernel_files *files;
    enum kernel_task_status status = kernel_task_existing_files_borrow(caller,&files);
    if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (status != KERNEL_TASK_STATUS_OK ||
        kernel_files_fallocate(files,(int64_t)request->arguments[0],
            (unsigned)request->arguments[1],(int64_t)request->arguments[2],
            (int64_t)request->arguments[3],&decoded->value) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_ftruncate(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t linux_result;
    enum kernel_task_status task_status;

    if ((int64_t)request->arguments[1] < 0) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    task_status = kernel_task_existing_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_ftruncate(files,
                               (int64_t)request->arguments[0],
                               request->arguments[1],
                               &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_fsync(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int datasync)
{
    struct kernel_files *files;
    int64_t result;
    enum kernel_task_status status = kernel_task_existing_files_borrow(caller, &files);
    if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        result = -KERNEL_EBADF;
    } else if (status != KERNEL_TASK_STATUS_OK ||
        kernel_files_sync(files, (int64_t)(int32_t)request->arguments[0],
                           datasync, &result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_sync_file_range(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t result;
    enum kernel_task_status status = kernel_task_existing_files_borrow(caller, &files);
    if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE)
        result = -KERNEL_EBADF;
    else if (status != KERNEL_TASK_STATUS_OK ||
        kernel_files_sync_file_range(files, (int32_t)request->arguments[0],
            (int64_t)request->arguments[1], (int64_t)request->arguments[2],
            (unsigned)request->arguments[3], &result))
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_sync(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int filesystem_only)
{
    int64_t result = 0;
    if (filesystem_only) {
        struct kernel_files *files;
        enum kernel_task_status status = kernel_task_existing_files_borrow(caller, &files);
        if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) result = -KERNEL_EBADF;
        else if (status != KERNEL_TASK_STATUS_OK ||
                 kernel_files_syncfs(files, (int64_t)(int32_t)request->arguments[0], &result) != KERNEL_FILES_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else {
        const struct kernel_fs_context *fs;
        if (kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        KERNEL_FS_PATHS(paths, fs);
        kernel_vfs_sync_all(paths.root);
        kernel_block_sync_buffered();
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_pipe2(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) !=
            KERNEL_TASK_STATUS_OK ||
        kernel_files_pipe2(files,
                           mm,
                           request->arguments[0],
                           request->arguments[1],
                           &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}


/* The running task owns these wrappers. The file layer checks the table
 * and, for path operations, snapshots the shared directory state. */
static inline enum kernel_task_status borrow_io_resources(struct kernel_task *caller,
    struct kernel_files **files, struct kernel_mm **mm, const struct kernel_fs_context **fs)
{
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    if (__builtin_expect(caller == kernel_cpu_current()->current &&
            caller->arch.user_mode == 1 && caller->state == KERNEL_THREAD_STATE_RUNNING &&
            caller->mm.state == KERNEL_MM_LIVE && caller->files.state == KERNEL_FILES_LIVE, 1)) {
        *files = &caller->files;
        *mm = &caller->mm;
        if (fs) *fs = &caller->fs;
        return KERNEL_TASK_STATUS_OK;
    }
#endif
    return fs ? kernel_task_file_path_borrow(caller, files, fs, mm, false)
              : kernel_task_file_io_borrow(caller, files, mm);
}

/* Scalar descriptor operations all acquire the same resources. Keep the
 * offset error before descriptor lookup and account only a completed call. */
static inline __attribute__((always_inline)) enum kernel_syscall_status scalar_io(
    struct kernel_task *caller, const uint64_t args[4],
    struct kernel_syscall_result *decoded, bool writing, bool positioned)
{
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if (positioned && args[3] > INT64_MAX) {
        decoded->value=-KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    struct kernel_files *files;
    struct kernel_mm *mm;
    enum kernel_task_status status = borrow_io_resources(caller, &files, &mm, NULL);
    if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (status) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    int64_t value;
    int64_t fd=(int64_t)args[0];
    enum kernel_files_status st;
    if (positioned)
        st=writing ? kernel_files_pwrite(files,mm,fd,args[1],args[2],(int64_t)args[3],&value) :
                     kernel_files_pread(files,mm,fd,args[1],args[2],(int64_t)args[3],&value);
    else
        st=writing ? kernel_files_write(files,mm,fd,args[1],args[2],&value) :
                     kernel_files_read(files,mm,fd,args[1],args[2],&value);
    if (st) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    unsigned direction=writing ? KERNEL_IO_ACCOUNT_WRITE : KERNEL_IO_ACCOUNT_READ;
#if defined(__riscv) || defined(__loongarch__) || defined(__aarch64__)
    kernel_task_account_io_return_inline(caller,value,direction);
#else
    kernel_task_account_io_return(caller,value,direction);
#endif
    decoded->value=value;
    return KERNEL_SYSCALL_STATUS_OK;
}

#if defined(__aarch64__)
int64_t kernel_syscall_direct_io(struct kernel_task *caller, uint64_t number, const uint64_t args[4])
{
    struct kernel_syscall_result result;
    bool writing = number == LINUX_SYSCALL_WRITE || number == LINUX_SYSCALL_PWRITE64;
    if (scalar_io(caller, args, &result, writing, number >= LINUX_SYSCALL_PREAD64))
        __builtin_trap();
    return result.value;
}
#endif

enum kernel_syscall_status syscall_handle_read(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{ return scalar_io(caller,request->arguments,decoded,false,false); }

enum kernel_syscall_status syscall_handle_write(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{ return scalar_io(caller,request->arguments,decoded,true,false); }

enum kernel_syscall_status syscall_handle_pread64(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{ return scalar_io(caller,request->arguments,decoded,false,true); }

enum kernel_syscall_status syscall_handle_pwrite64(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{ return scalar_io(caller,request->arguments,decoded,true,true); }

enum kernel_syscall_status syscall_handle_readv(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        kernel_task_account_io_return(caller, -KERNEL_EBADF, KERNEL_IO_ACCOUNT_READ | KERNEL_IO_ACCOUNT_VECTOR);
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_readv(files, mm,
                           (int64_t)request->arguments[0],
                           request->arguments[1],
                           request->arguments[2],
                           &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    kernel_task_account_io_return(caller, linux_result, KERNEL_IO_ACCOUNT_READ | KERNEL_IO_ACCOUNT_VECTOR);
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_positioned_iov(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    /* Both 64-bit architectures pass the full low word in argument four. */
    int64_t offset = (int64_t)request->arguments[3];
    int v2=request->number==286U || request->number==287U;
    if (offset < (v2?-1:0)) {
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    unsigned direction = (request->number == 69U || request->number == 286U ?
        KERNEL_IO_ACCOUNT_READ : KERNEL_IO_ACCOUNT_WRITE) | KERNEL_IO_ACCOUNT_VECTOR;
    enum kernel_task_status task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        kernel_task_account_io_return(caller, -KERNEL_EBADF, direction);
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status;
    if (v2) {
        uint32_t flags=(uint32_t)request->arguments[5];
        status=request->number==286U
            ? kernel_files_preadv2(files,mm,(int64_t)request->arguments[0],request->arguments[1],
                request->arguments[2],offset,flags,&decoded->value)
            : kernel_files_pwritev2(files,mm,(int64_t)request->arguments[0],request->arguments[1],
                request->arguments[2],offset,flags,&decoded->value);
    } else status = request->number == 69U
        ? kernel_files_preadv(files, mm, (int64_t)request->arguments[0],
            request->arguments[1], request->arguments[2], offset, &decoded->value)
        : kernel_files_pwritev(files, mm, (int64_t)request->arguments[0],
            request->arguments[1], request->arguments[2], offset, &decoded->value);
    if (status == KERNEL_FILES_STATUS_OK)
        kernel_task_account_io_return(caller, decoded->value, direction);
    return status == KERNEL_FILES_STATUS_OK ? KERNEL_SYSCALL_STATUS_OK
                                          : KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
}

enum kernel_syscall_status syscall_handle_cachestat(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    enum kernel_task_status status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (status != KERNEL_TASK_STATUS_OK ||
        kernel_files_cachestat(files, mm, (uint32_t)request->arguments[0],
            request->arguments[1], request->arguments[2], (uint32_t)request->arguments[3],
            &decoded->value) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_sendfile(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_sendfile(files, mm, (int32_t)request->arguments[0],
            (int32_t)request->arguments[1], request->arguments[2],
            request->arguments[3], &value) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    kernel_task_account_io_return(caller, value, KERNEL_IO_ACCOUNT_READ | KERNEL_IO_ACCOUNT_WRITE);
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_lseek(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_existing_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_lseek(files,
                           (int64_t)request->arguments[0],
                           (int64_t)request->arguments[1],
                           request->arguments[2],
                           &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_fstat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = borrow_io_resources(caller, &files, &mm, NULL);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_fstat(files,
                           mm,
                           (int64_t)request->arguments[0],
                           request->arguments[1],
                           &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_newfstatat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = borrow_io_resources(caller, &files, &mm, &fs);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_fstatat(files,
                             fs,
                             mm,
                             (int32_t)request->arguments[0],
                             request->arguments[1],
                             request->arguments[2],
                             (uint32_t)request->arguments[3],
                             &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_statx(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;const struct kernel_fs_context *fs;struct kernel_mm *mm;
    enum kernel_task_status status=borrow_io_resources(caller, &files, &mm, &fs);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if(status==KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {decoded->value=-KERNEL_EBADF;return KERNEL_SYSCALL_STATUS_OK;}
    if(status!=KERNEL_TASK_STATUS_OK ||
        kernel_files_statx(files,fs,mm,(int32_t)request->arguments[0],request->arguments[1],
                         (uint32_t)request->arguments[2],(uint32_t)request->arguments[3],request->arguments[4],
                         &decoded->value)!=KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_faccessat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status =
        borrow_io_resources(caller,&files,&mm,&fs);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_faccessat(files, fs, mm,
            (int32_t)request->arguments[0], request->arguments[1],
            (uint32_t)request->arguments[2],
            request->number == 439U ? (uint32_t)request->arguments[3] : 0,
            &linux_result) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_dup(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_dup(files,
                         (int64_t)request->arguments[0],
                         &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}


enum kernel_syscall_status syscall_handle_dup3(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_dup3(files,
                          (int64_t)request->arguments[0],
                          (int64_t)request->arguments[1],
                          request->arguments[2],
                          &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

static enum kernel_syscall_status fcntl_args(
    struct kernel_task *caller,
    const uint64_t args[3],
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    const uint32_t fd = (uint32_t)args[0];
    const uint32_t command = (uint32_t)args[1];
    /* The third argument can be a pointer. Only scalar commands narrow it. */
    const uint64_t argument = args[2];
    int64_t linux_result;
    enum kernel_task_status task_status;

    if (command==KERNEL_FILES_F_GETFD || command==KERNEL_FILES_F_GETFL) {
        task_status=borrow_io_resources(caller,&files,&mm,NULL);
        if (task_status==KERNEL_TASK_STATUS_OK) {
            decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
            return kernel_files_fcntl(files,fd,command,argument,&decoded->value)
                ? KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT : KERNEL_SYSCALL_STATUS_OK;
        }
    }
    /* Only duplication can allocate a slot and needs the current NOFILE limit. */
    task_status = command==KERNEL_FILES_F_DUPFD || command==KERNEL_FILES_F_DUPFD_CLOEXEC
        ? kernel_task_files_borrow(caller, &files) : kernel_task_existing_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    if (command == KERNEL_FILES_F_GETLK ||
        command == KERNEL_FILES_F_SETLK ||
        command == KERNEL_FILES_F_SETLKW ||
        command == KERNEL_FILES_F_OFD_GETLK ||
        command == KERNEL_FILES_F_OFD_SETLK ||
        command == KERNEL_FILES_F_OFD_SETLKW) {
        if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK ||
            kernel_files_fcntl_lock(files, mm, caller, fd, command, argument,
                                    &linux_result) != KERNEL_FILES_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    } else if (kernel_files_fcntl(files, fd, command, argument,
                                  &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_fcntl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{ return fcntl_args(caller,request->arguments,decoded); }

enum kernel_syscall_status syscall_handle_getdents64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded);

struct linux_interface_request {
    char name[16];
    union {
        uint16_t flags;
        int32_t value;
        struct {
            uint16_t family, port;
            uint32_t address;
            uint8_t zero[8];
        } address;
        struct {
            uint16_t family;
            uint8_t bytes[14];
        } hardware;
        uint8_t bytes[24];
    } data;
};

struct linux_interface_configuration {
    int32_t length;
    uint32_t padding;
    uint64_t buffer;
};

struct linux_route_entry {
    uint64_t pad1;
    struct { uint16_t family, port; uint32_t address; uint8_t zero[8]; } destination, gateway, mask;
    uint16_t flags, pad2;
    uint32_t padding;
    uint64_t pad3, pad4;
    int16_t metric;
    uint8_t padding2[6];
    uint64_t device, mtu, window;
    uint16_t irtt;
    uint8_t padding3[6];
};

_Static_assert(sizeof(struct linux_interface_request) == 40U, "RV64 ifreq");
_Static_assert(sizeof(struct linux_interface_configuration) == 16U, "RV64 ifconf");
_Static_assert(sizeof(struct linux_route_entry) == 120U, "LP64 rtentry");

static int interface_ioctl_command(uint32_t command)
{
    switch (command) {
    case 0x890b: /* SIOCADDRT */
    case 0x890c: /* SIOCDELRT */
    case 0x8910: /* SIOCGIFNAME */
    case 0x8912: /* SIOCGIFCONF */
    case 0x8913: /* SIOCGIFFLAGS */
    case 0x8914: /* SIOCSIFFLAGS */
    case 0x8915: /* SIOCGIFADDR */
    case 0x8916: /* SIOCSIFADDR */
    case 0x8936: /* SIOCDIFADDR (IPv6) */
    case 0x8919: /* SIOCGIFBRDADDR */
    case 0x891a: /* SIOCSIFBRDADDR */
    case 0x891b: /* SIOCGIFNETMASK */
    case 0x891c: /* SIOCSIFNETMASK */
    case 0x8921: /* SIOCGIFMTU */
    case 0x8922: /* SIOCSIFMTU */
    case 0x8927: /* SIOCGIFHWADDR */
    case 0x8933: /* SIOCGIFINDEX */
    case 0x8942: /* SIOCGIFTXQLEN */
        return 1;
    default:
        return 0;
    }
}

static int64_t interface_ipv6_ioctl(const struct kernel_net_namespace *ns,struct kernel_mm *mm,uint32_t command,uint64_t user)
{
    if(!kernel_credentials_capable(kernel_credentials_current(),KERNEL_CAP_NET_ADMIN))return -KERNEL_EPERM;
    size_t copied=0;
    if(command==0x8916 || command==0x8936) {
        struct {uint8_t address[16];uint32_t prefix,index;} request;
        _Static_assert(sizeof(request)==24 && __builtin_offsetof(__typeof__(request),index)==20,"in6_ifreq");
        if(kernel_copy_from_user(mm,&request,user,sizeof(request),&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=sizeof(request))return -KERNEL_EFAULT;
        return kernel_socket_ipv6_address(ns, request.index,request.address,request.prefix,command==0x8936);
    }
    struct {uint8_t destination[16],source[16],gateway[16];uint32_t type;uint16_t dst_len,src_len;
        uint32_t metric;uint32_t pad;uint64_t info;uint32_t flags;int32_t index;} route;
    _Static_assert(sizeof(route)==80 && __builtin_offsetof(__typeof__(route),info)==64 &&
        __builtin_offsetof(__typeof__(route),flags)==72 && __builtin_offsetof(__typeof__(route),index)==76,"LP64 in6_rtmsg");
    if(kernel_copy_from_user(mm,&route,user,sizeof(route),&copied)!=KERNEL_UACCESS_STATUS_OK || copied!=sizeof(route))return -KERNEL_EFAULT;
    uint8_t zero[16]={0};
    if(route.dst_len || route.src_len || __builtin_memcmp(route.destination,zero,16) ||
       __builtin_memcmp(route.source,zero,16) || (route.flags&~3U) ||
       (command==0x890b && !(route.flags&2U)) || (route.metric && route.metric!=1024) ||
       route.info || route.type)return -KERNEL_EOPNOTSUPP;
    return kernel_socket_ipv6_gateway(ns, (uint32_t)route.index,route.gateway,command==0x890c?((route.flags&2U)?2:1):0);
}
static int64_t interface_route_ioctl(const struct kernel_net_namespace *ns,struct kernel_mm *mm, uint32_t command,
                                     uint64_t user_route)
{
    struct linux_route_entry route;
    size_t copied = 0;
    char name[16] = {0};
    if (kernel_copy_from_user(mm, &route, user_route, sizeof(route), &copied) !=
            KERNEL_UACCESS_STATUS_OK || copied != sizeof(route))
        return -KERNEL_EFAULT;
    if (!kernel_credentials_capable(kernel_credentials_current(), KERNEL_CAP_NET_ADMIN))
        return -KERNEL_EPERM;
    if (route.destination.family != KERNEL_SOCKET_AF_INET ||
        (route.mask.family != 0 && route.mask.family != KERNEL_SOCKET_AF_INET) ||
        (route.gateway.family != 0 && route.gateway.family != KERNEL_SOCKET_AF_INET))
        return -KERNEL_EAFNOSUPPORT;
    if (route.destination.address || route.mask.address ||
        (route.flags & ~3U) ||
        (command == 0x890b && (!(route.flags & 2U) || !route.gateway.address ||
                               route.gateway.family != KERNEL_SOCKET_AF_INET)) ||
        (route.gateway.address && route.gateway.family != KERNEL_SOCKET_AF_INET) ||
        route.metric > 1 || route.mtu || route.window || route.irtt)
        return -KERNEL_EOPNOTSUPP;
    if (route.device) {
        copied = 0;
        if (kernel_copy_from_user(mm, name, route.device, sizeof(name) - 1U, &copied) !=
                KERNEL_UACCESS_STATUS_OK || copied != sizeof(name) - 1U)
            return -KERNEL_EFAULT;
    }
    return kernel_socket_default_route(ns, route.device ? name : 0,
                                        route.gateway.address, command == 0x890c);
}

static int64_t interface_configuration_ioctl(const struct kernel_net_namespace *ns,struct kernel_mm *mm,
                                             uint64_t user_configuration)
{
    struct linux_interface_configuration configuration;
    struct kernel_socket_interface snapshot;
    int32_t total = 0;
    size_t copied = 0;
    if (kernel_copy_from_user(mm, &configuration, user_configuration,
                              sizeof(configuration), &copied) !=
            KERNEL_UACCESS_STATUS_OK || copied != sizeof(configuration))
        return -KERNEL_EFAULT;

    for (uint32_t ordinal = 0;; ordinal++) {
        int result = kernel_socket_ifconf_nth(ns, ordinal, &snapshot);
        if (result == -KERNEL_ENODEV) break;
        if (result != 0) return result;
        if (snapshot.address == 0U) continue;
        if (configuration.buffer != 0U) {
            struct linux_interface_request interface = {0};
            if ((int64_t)configuration.length - total <
                    (int64_t)sizeof(interface))
                break;
            __builtin_memcpy(interface.name, snapshot.name, sizeof(interface.name));
            interface.data.address.family = KERNEL_SOCKET_AF_INET;
            interface.data.address.address = snapshot.address;
            /* 逐条交付完整记录；后续 fault 保留前缀且不发布新 ifc_len。 */
            copied = 0;
            if (kernel_copy_to_user(mm, configuration.buffer + (uint32_t)total,
                                    &interface, sizeof(interface), &copied) !=
                    KERNEL_UACCESS_STATUS_OK || copied != sizeof(interface))
                return -KERNEL_EFAULT;
        }
        total += (int32_t)sizeof(struct linux_interface_request);
    }
    /* Linux 只写长度，保留调用者 ifconf 的 padding 与指针。 */
    copied = 0;
    if (kernel_copy_to_user(mm, user_configuration, &total, sizeof(total),
                            &copied) != KERNEL_UACCESS_STATUS_OK ||
        copied != sizeof(total))
        return -KERNEL_EFAULT;
    return 0;
}

static int64_t interface_request_ioctl(const struct kernel_net_namespace *ns,struct kernel_mm *mm, uint32_t command,
                                      uint64_t user_interface)
{
    struct linux_interface_request interface;
    struct kernel_socket_interface snapshot;
    char name[16];
    int alias = 0, result;
    size_t copied = 0;
    if (kernel_copy_from_user(mm, &interface, user_interface, sizeof(interface),
                              &copied) != KERNEL_UACCESS_STATUS_OK ||
        copied != sizeof(interface))
        return -KERNEL_EFAULT;
    interface.name[sizeof(interface.name) - 1U] = 0;
    if ((command == 0x8914 || command == 0x8916 || command == 0x891a || command == 0x891c ||
         command == 0x8922) &&
        !kernel_credentials_capable(kernel_credentials_current(), KERNEL_CAP_NET_ADMIN))
        return -KERNEL_EPERM;
    if ((command == 0x8916 || command == 0x891a || command == 0x891c) &&
        interface.data.address.family != KERNEL_SOCKET_AF_INET)
        return -KERNEL_EINVAL;
    if (command == 0x8910) {
        result = kernel_socket_interface_index(ns, (uint32_t)interface.data.value,
                                               &snapshot);
    } else {
        __builtin_memcpy(name, interface.name, sizeof(name));
        for (size_t i = 0; i < sizeof(name) && name[i] != 0; i++) {
            if (name[i] == ':') { name[i] = 0; alias = 1; break; }
        }
        result = kernel_socket_interface_get(ns, name, &snapshot);
    }
    if (result != 0) return result;

    switch (command) {
    case 0x8910:
        for (size_t i = 0; i < sizeof(interface.name) - 1U; i++) {
            interface.name[i] = snapshot.name[i];
            if (snapshot.name[i] == 0) break;
        }
        break;
    case 0x8913:
        interface.data.flags = snapshot.flags;
        break;
    case 0x8914:
        if (alias) return -KERNEL_EADDRNOTAVAIL;
        return kernel_socket_interface_set_flags(ns, name, interface.data.flags);
    case 0x8916:
    case 0x891a:
    case 0x891c:
        if (alias) return -KERNEL_EOPNOTSUPP;
        return kernel_socket_interface_set_ipv4(ns, name, command, interface.data.address.address);
    case 0x8922:
        return kernel_socket_interface_set_mtu(ns, name, interface.data.value);
    case 0x8915:
    case 0x8919:
    case 0x891b:
        if (alias || snapshot.address == 0U) return -KERNEL_EADDRNOTAVAIL;
        __builtin_memset(&interface.data.address, 0, sizeof(interface.data.address));
        interface.data.address.family = KERNEL_SOCKET_AF_INET;
        interface.data.address.address = command == 0x8915
            ? snapshot.address : command == 0x8919 ? snapshot.ipv4_broadcast : snapshot.netmask;
        break;
    case 0x8921:
        interface.data.value = (int32_t)snapshot.mtu;
        break;
    case 0x8927:
        interface.data.hardware.family = snapshot.hardware_type;
        __builtin_memcpy(interface.data.hardware.bytes, snapshot.mac,
                         sizeof(snapshot.mac));
        break;
    case 0x8933:
        interface.data.value = (int32_t)snapshot.index;
        break;
    case 0x8942:
        /* As in RTM_GETLINK, the interface submits directly to the driver. */
        interface.data.value = 0;
        break;
    default:
        return -KERNEL_ENOTTY;
    }
    copied = 0;
    if (kernel_copy_to_user(mm, user_interface, &interface, sizeof(interface),
                            &copied) != KERNEL_UACCESS_STATUS_OK ||
        copied != sizeof(interface))
        return -KERNEL_EFAULT;
    return 0;
}

enum kernel_syscall_status syscall_handle_ioctl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_open_file_description *file = 0;
    struct kernel_mm *mm;
    int64_t linux_result;
    uint32_t command = (uint32_t)request->arguments[1];
    bool installed_only = command == KERNEL_FILES_FIONREAD ||
        command == KERNEL_FILES_FIONBIO || command == KERNEL_FILES_FIOASYNC;
    enum kernel_task_status task_status = installed_only ?
        kernel_task_file_io_borrow(caller, &files, &mm) :
        kernel_task_files_borrow(caller, &files);

    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    if (!installed_only && interface_ioctl_command(command)) {
        KERNEL_SERVICE_SCOPE(service);
        enum kernel_syscall_status status = KERNEL_SYSCALL_STATUS_OK;
        if (kernel_files_pin_data(files, (int32_t)request->arguments[0],
                             &file, &linux_result) != KERNEL_FILES_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        if (linux_result == 0 && kernel_open_file_socket(file) == 0)
            linux_result = -KERNEL_ENOTTY;
        if (linux_result == 0) {
            const struct kernel_net_namespace *ns=kernel_socket_net_namespace(kernel_open_file_socket(file));
            if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK) {
                status = KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            } else if (kernel_socket_family(kernel_open_file_socket(file))==KERNEL_SOCKET_AF_INET6 &&
                       ((uint32_t)request->arguments[1]==0x8916 || (uint32_t)request->arguments[1]==0x8936 ||
                        (uint32_t)request->arguments[1]==0x890b || (uint32_t)request->arguments[1]==0x890c)) {
                linux_result=interface_ipv6_ioctl(ns,mm,(uint32_t)request->arguments[1],request->arguments[2]);
            } else if ((uint32_t)request->arguments[1] == 0x8936) {
                linux_result=-KERNEL_ENOTTY;
            } else if ((uint32_t)request->arguments[1] == 0x890b ||
                       (uint32_t)request->arguments[1] == 0x890c) {
                linux_result = interface_route_ioctl(ns,mm, (uint32_t)request->arguments[1],
                                                      request->arguments[2]);
            } else if ((uint32_t)request->arguments[1] == 0x8912) {
                linux_result = interface_configuration_ioctl(ns,mm, request->arguments[2]);
            } else {
                linux_result = interface_request_ioctl(ns,mm, (uint32_t)request->arguments[1],
                                                       request->arguments[2]);
            }
        }
        if (file != 0 && kernel_open_file_release(&file) !=
                             KERNEL_OPEN_FILE_STATUS_OK)
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        if (status != KERNEL_SYSCALL_STATUS_OK) return status;
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = linux_result;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if ((!installed_only && kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK) ||
        kernel_files_ioctl(files, mm, (int64_t)request->arguments[0],
                           command, request->arguments[2],
                           &linux_result) != KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_getdents64(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_getdents(files,
                              mm,
                              (uint32_t)request->arguments[0],
                              request->arguments[1],
                              (uint32_t)request->arguments[2],
                              &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_writev(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        kernel_task_account_io_return(caller, -KERNEL_EBADF, KERNEL_IO_ACCOUNT_WRITE | KERNEL_IO_ACCOUNT_VECTOR);
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_writev(files,
                            mm,
                            (int64_t)request->arguments[0],
                            request->arguments[1],
                            request->arguments[2],
                            &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    kernel_task_account_io_return(caller, linux_result, KERNEL_IO_ACCOUNT_WRITE | KERNEL_IO_ACCOUNT_VECTOR);
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

static inline enum kernel_syscall_status close_fd_arg(
    struct kernel_task *caller,
    int64_t fd,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_existing_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_close(files,
                           fd,
                           &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_close(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    return close_fd_arg(caller,(int64_t)request->arguments[0],decoded);
}

#if (defined(__loongarch__) || defined(__riscv)) && !BOAROS_COST_DIAGNOSTICS
int64_t kernel_syscall_direct_file(struct kernel_task *caller, uint64_t number, const uint64_t args[4])
{
    struct kernel_syscall_result result;
    enum kernel_syscall_status status;
    if (number==LINUX_SYSCALL_FCNTL) {
        uint32_t cmd=(uint32_t)args[1];
        if (cmd==KERNEL_FILES_F_GETFL || cmd==KERNEL_FILES_F_GETFD || cmd==KERNEL_FILES_F_CREATED_QUERY)
            return kernel_files_current_flags(&caller->files,args[0],cmd);
        status=fcntl_args(caller,args,&result);
    } else if (number==LINUX_SYSCALL_OPENAT)
        status=openat_args(caller,args,&result,false);
    else if (number==LINUX_SYSCALL_CLOSE)
        status=close_fd_arg(caller,(int64_t)args[0],&result);
    else
        status=scalar_io(caller,args,&result,number==LINUX_SYSCALL_WRITE,false);
    if (status) __builtin_trap();
    return result.value;
}
#endif

enum kernel_syscall_status syscall_handle_ppoll(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_ppoll(files,
                           mm,
                           caller,
                           request->arguments[0],
                           (uint32_t)request->arguments[1],
                           request->arguments[2],
                           request->arguments[3],
                           (size_t)request->arguments[4],
                           &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_pselect6(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_pselect6(files,
                              mm,
                              caller,
                              (int64_t)request->arguments[0],
                              request->arguments[1],
                              request->arguments[2],
                              request->arguments[3],
                              request->arguments[4],
                              request->arguments[5],
                              &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_epoll_create1(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    int64_t linux_result;
    enum kernel_task_status task_status;

    task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_files_epoll_create1(files,
                                   (uint32_t)request->arguments[0],
                                   &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_epoll_ctl(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    int64_t linux_result;
    enum kernel_task_status task_status;
    uint32_t events = 0U;
    uint64_t data = 0U;
    int32_t op = (int32_t)request->arguments[1];

    task_status = kernel_task_file_io_borrow(caller, &files, &mm);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }

    if (op != 2 /* EPOLL_CTL_DEL */) {
        struct {
            uint32_t events;
            uint32_t _pad;
            uint64_t data;
        } u_event;
        size_t copied = 0U;
        enum kernel_uaccess_status u_status;

        if (request->arguments[3] == 0U) {
            decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
            decoded->value = -KERNEL_EFAULT;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        u_status = kernel_copy_from_user(mm,
                                         &u_event,
                                         request->arguments[3],
                                         sizeof(u_event),
                                         &copied);
        if (u_status == KERNEL_UACCESS_STATUS_FAULT) {
            decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
            decoded->value = -KERNEL_EFAULT;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        if (u_status != KERNEL_UACCESS_STATUS_OK || copied != sizeof(u_event)) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
        events = u_event.events;
        data = u_event.data;
    }

    if (kernel_files_epoll_ctl(files,
                               (int32_t)request->arguments[0],
                               op,
                               (int32_t)request->arguments[2],
                               events,
                               data,
                               &linux_result) != KERNEL_FILES_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = linux_result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_epoll_pwait(
    struct kernel_task *caller, const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files; struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status status=kernel_task_file_io_borrow(caller, &files, &mm);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if(status==KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE){decoded->value=-KERNEL_EBADF;return KERNEL_SYSCALL_STATUS_OK;}
    if (status) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status result=request->number==441U
        ? kernel_files_epoll_pwait2(files,mm,caller,(int32_t)request->arguments[0],request->arguments[1],
            (int32_t)request->arguments[2],request->arguments[3],request->arguments[4],request->arguments[5],&value)
        : kernel_files_epoll_pwait(files,mm,caller,(int32_t)request->arguments[0],request->arguments[1],
            (int32_t)request->arguments[2],(int32_t)request->arguments[3],request->arguments[4],request->arguments[5],&value);
    if(result) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->value=value;return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_directory_change(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = request->number == 51
        ? kernel_files_chroot(files, fs, mm, request->arguments[0], &value)
        : request->number == 50 ? kernel_files_fchdir(files, fs,
                (int64_t)request->arguments[0], &value)
            : kernel_files_chdir(files, fs, mm, request->arguments[0], &value);
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_getcwd(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_getcwd(files, fs, mm, request->arguments[0],
                                       request->arguments[1], &value);
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_linkat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_linkat(files, fs, mm,
        (int32_t)request->arguments[0], request->arguments[1],
        (int32_t)request->arguments[2], request->arguments[3],
        (uint32_t)request->arguments[4], &value);
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_renameat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int with_flags)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_renameat(files, fs, mm, (int32_t)request->arguments[0],
                request->arguments[1], (int32_t)request->arguments[2],
                request->arguments[3], with_flags ? (uint32_t)request->arguments[4] : 0U,
                &value);
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_utimensat(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = kernel_files_utimensat(files, fs, mm, (int32_t)request->arguments[0],
              request->arguments[1], request->arguments[2],
              (uint32_t)request->arguments[3], &value);
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_statfs(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded, int by_fd)
{
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_mm *mm;
    int64_t value;
    enum kernel_task_status task_status = kernel_task_files_borrow(caller, &files);
    if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
        decoded->value = -KERNEL_EBADF;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (task_status != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(caller, &fs) != KERNEL_TASK_STATUS_OK ||
        kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status = by_fd ? kernel_files_fstatfs(files, mm, (int32_t)request->arguments[0],
                                               request->arguments[1], &value)
            : kernel_files_statfs(files, fs, mm, request->arguments[0],
                                               request->arguments[1], &value);
    if (status != KERNEL_FILES_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = value;
    return KERNEL_SYSCALL_STATUS_OK;
}

static int import_xattrat(struct kernel_mm *mm,const struct kernel_syscall_request *request,
                          struct kernel_files_xattr_request *op)
{
    uint32_t at=(uint32_t)request->arguments[2];
    op->relative=1;
    op->operation=request->number-463U;
    op->path=request->arguments[1];
    op->nofollow=!!(at&KERNEL_FILES_AT_SYMLINK_NOFOLLOW);
    op->empty_path=!!(at&KERNEL_FILES_AT_EMPTY_PATH);
    if (op->operation==KERNEL_XATTR_LIST) {
        op->value=request->arguments[3];
        op->size=request->arguments[4];
    } else {
        op->name=request->arguments[3];
        if (op->operation!=KERNEL_XATTR_REMOVE) {
            struct { uint64_t value; uint32_t size,flags; } args;
            int err=copy_sized_argument(mm,request->arguments[4],request->arguments[5],
                                        &args,sizeof(args));
            if (err) return err;
            if (op->operation==KERNEL_XATTR_GET && args.flags) return -KERNEL_EINVAL;
            op->value=args.value;
            op->size=args.size;
            op->flags=args.flags;
        }
    }
    return (at&~(KERNEL_FILES_AT_EMPTY_PATH|KERNEL_FILES_AT_SYMLINK_NOFOLLOW)) ? -KERNEL_EINVAL : 0;
}

enum kernel_syscall_status syscall_handle_xattr(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    struct kernel_files_xattr_request operation={.fd=(int32_t)request->arguments[0]};
    struct kernel_files *files;struct kernel_mm *mm;const struct kernel_fs_context *fs;
    enum kernel_task_status status=borrow_io_resources(caller,&files,&mm,&fs);
    if (status==KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
        decoded->action=KERNEL_SYSCALL_ACTION_RETURN;decoded->value=-KERNEL_EBADF;return KERNEL_SYSCALL_STATUS_OK;
    }
    if (status!=KERNEL_TASK_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if (request->number>=463U) {
        int err=import_xattrat(mm,request,&operation);
        if (err) { decoded->value=err;return KERNEL_SYSCALL_STATUS_OK; }
    } else {
        unsigned index=(unsigned)request->number-5U,variant=index%3U;
        operation.operation=index/3U;
        operation.by_fd=variant==2U;
        operation.nofollow=variant==1U;
        operation.path=request->arguments[0];
        if (operation.operation==KERNEL_XATTR_LIST) {
            operation.value=request->arguments[1];operation.size=request->arguments[2];
        } else {
            operation.name=request->arguments[1];
            if (operation.operation!=KERNEL_XATTR_REMOVE) {
                operation.value=request->arguments[2];operation.size=request->arguments[3];
                if (operation.operation==KERNEL_XATTR_SET) operation.flags=(uint32_t)request->arguments[4];
            }
        }
    }
    int64_t result;
    if (kernel_files_xattr(files,fs,mm,&operation,&result)!=KERNEL_FILES_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->value=result;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_close_range(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value=kernel_task_close_range(caller,(uint32_t)request->arguments[0],
        (uint32_t)request->arguments[1],(uint32_t)request->arguments[2]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_flock(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;int64_t value;
    enum kernel_task_status status=kernel_task_existing_files_borrow(caller,&files);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if(status==KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE){decoded->value=-KERNEL_EBADF;return KERNEL_SYSCALL_STATUS_OK;}
    if(status || kernel_files_flock(files,caller,(int32_t)request->arguments[0],
        (uint32_t)request->arguments[1],&value))return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->value=value;return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_copy_range(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;struct kernel_mm *mm;int64_t value;
    enum kernel_task_status status=kernel_task_file_io_borrow(caller, &files, &mm);
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if(status==KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE){decoded->value=-KERNEL_EBADF;return KERNEL_SYSCALL_STATUS_OK;}
    if (status ||
        kernel_files_copy_range(files,mm,(int32_t)request->arguments[0],request->arguments[1],
            (int32_t)request->arguments[2],request->arguments[3],request->arguments[4],
            (uint32_t)request->arguments[5],&value)) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    kernel_task_account_io_return(caller, value, KERNEL_IO_ACCOUNT_READ | KERNEL_IO_ACCOUNT_WRITE);
    decoded->value=value;return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_file_advice(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    if (kernel_task_files_borrow(caller,&files)) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    int explicit_readahead=request->number==213U;
    if (kernel_files_advise(files,(int32_t)request->arguments[0],(int64_t)request->arguments[1],
        (int64_t)request->arguments[2],explicit_readahead?3:(int32_t)request->arguments[3],
        explicit_readahead,&decoded->value)) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_splice(struct kernel_task *caller,
    const struct kernel_syscall_request *request,struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;struct kernel_mm *mm;
    decoded->action=KERNEL_SYSCALL_ACTION_RETURN;
    enum kernel_task_status borrow = request->number == 77
        ? kernel_task_files_borrow(caller, &files)
        : kernel_task_file_io_borrow(caller, &files, &mm);
    if (borrow != KERNEL_TASK_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    enum kernel_files_status status;
    const uint64_t *a=request->arguments;
    if(request->number==75)status=kernel_files_vmsplice(files,mm,(int32_t)a[0],a[1],a[2],(uint32_t)a[3],&decoded->value);
    else if(request->number==77)status=kernel_files_tee(files,(int32_t)a[0],(int32_t)a[1],a[2],(uint32_t)a[3],&decoded->value);
    else status=kernel_files_splice(files,mm,(int32_t)a[0],a[1],(int32_t)a[2],a[3],a[4],(uint32_t)a[5],&decoded->value);
    return status?KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT:KERNEL_SYSCALL_STATUS_OK;
}
