#include "exec_internal.h"
#include <kernel/credentials.h>
#include <kernel/personality.h>
#include <kernel/ptrace.h>

#include <kernel/errno.h>
#include <kernel/elf64_source.h>
#include <arch/elf.h>
#include <kernel/exec.h>
#include <kernel/files.h>
#include <kernel/fs_context.h>
#include <kernel/heap.h>
#include <kernel/mm.h>
#include <kernel/open_file.h>
#include <kernel/page.h>
#include <kernel/task.h>
#include <kernel/scheduler.h>
#include <kernel/task_state.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define KERNEL_EXEC_INITIAL_STRING_CAPACITY 256U
#define KERNEL_EXEC_INITIAL_VECTOR_CAPACITY 8U
#define KERNEL_EXEC_FD_NAME_PREFIX 32U

enum exec_capture_status {
    EXEC_CAPTURE_OK = 0,
    EXEC_CAPTURE_LINUX_ERROR,
    EXEC_CAPTURE_STATE,
};

static int mm_owner_absent(const struct kernel_mm *mm)
{
    return mm->state == KERNEL_MM_EMPTY ||
           mm->state == KERNEL_MM_MOVED ||
           mm->state == KERNEL_MM_RELEASED;
}

static int transaction_resources_empty(
    const struct kernel_exec_transaction *transaction)
{
    return transaction->executable_file == 0 &&
           transaction->interpreter_file == 0 &&
           transaction->path_file == 0 &&
           transaction->executable_source == 0 &&
           transaction->interpreter_source == 0 &&
           mm_owner_absent(&transaction->image.mm) &&
           mm_owner_absent(&transaction->retired_mm) &&
           (transaction->prepared_files.state == KERNEL_FILES_EMPTY ||
            transaction->prepared_files.state == KERNEL_FILES_RELEASED) &&
           (transaction->retired_files.state == KERNEL_FILES_EMPTY ||
            transaction->retired_files.state == KERNEL_FILES_RELEASED);
}

static void release_allocation(struct kernel_exec_transaction *transaction,
                              void **pointer)
{
    if (*pointer != transaction->inline_args && *pointer != transaction->inline_env &&
        *pointer != transaction->inline_bytes)
        kernel_heap_release(transaction->heap, *pointer);
    *pointer = 0;
}

enum kernel_exec_status kernel_exec_transaction_cleanup(
    struct kernel_exec_transaction *transaction)
{
    int failed = 0;

    if (transaction == 0 || transaction->heap == 0 ||
        transaction->state == KERNEL_EXEC_TRANSACTION_PREPARED) {
        return KERNEL_EXEC_STATUS_STATE;
    }
    if (transaction->exec_fs) {
        kernel_fs_context_exec_end(transaction->exec_fs);
        transaction->exec_fs=0;
    }
    kernel_credentials_put(transaction->credentials);
    transaction->credentials=0;
    kernel_exec_security_put(transaction->exec_security);
    transaction->exec_security=0;
    if ((transaction->prepared_files.state == KERNEL_FILES_LIVE ||
         transaction->prepared_files.state == KERNEL_FILES_CLEANUP) &&
        kernel_files_release_for_task(&transaction->prepared_files,
                                      transaction->cleanup_task)) failed = 1;
    if ((transaction->retired_files.state == KERNEL_FILES_LIVE ||
         transaction->retired_files.state == KERNEL_FILES_CLEANUP) &&
        kernel_files_release_for_task(&transaction->retired_files,
                                      transaction->cleanup_task)) failed = 1;
    if (kernel_exec_image_cleanup(transaction->heap,
                                  &transaction->image) !=
        KERNEL_EXEC_IMAGE_STATUS_OK) {
        failed = 1;
    }
    if (transaction->retired_mm.state == KERNEL_MM_LIVE ||
        transaction->retired_mm.state == KERNEL_MM_CLEANUP) {
        if (kernel_mm_release_for_task(&transaction->retired_mm,transaction->cleanup_task) !=
            KERNEL_MM_STATUS_OK) {
            failed = 1;
        }
    }
    if (transaction->interpreter_source != 0) {
        if (kernel_elf64_source_release(&transaction->interpreter_source) !=
            KERNEL_ELF64_SOURCE_STATUS_OK) {
            failed = 1;
        }
    }
    if (transaction->executable_source != 0) {
        if (kernel_elf64_source_release(&transaction->executable_source) !=
            KERNEL_ELF64_SOURCE_STATUS_OK) {
            failed = 1;
        }
    }
    if (transaction->interpreter_file != 0) {
        if (kernel_open_file_release(&transaction->interpreter_file) !=
            KERNEL_OPEN_FILE_STATUS_OK) {
            failed = 1;
        }
    }
    if (transaction->executable_file != 0) {
        if (kernel_open_file_release(&transaction->executable_file) !=
            KERNEL_OPEN_FILE_STATUS_OK) {
            failed = 1;
        }
    }
    if (transaction->path_file != 0 &&
        kernel_open_file_release(&transaction->path_file) !=
            KERNEL_OPEN_FILE_STATUS_OK) {
        failed = 1;
    }
    release_allocation(transaction, (void **)&transaction->environment);
    release_allocation(transaction, (void **)&transaction->arguments);
    release_allocation(transaction, (void **)&transaction->string_bytes);
    release_allocation(transaction, (void **)&transaction->original_path);
    if (!failed && transaction_resources_empty(transaction)) {
        __atomic_store_n(&transaction->state,KERNEL_EXEC_TRANSACTION_EMPTY_CLEANUP,__ATOMIC_RELEASE);
        return KERNEL_EXEC_STATUS_OK;
    }
    return KERNEL_EXEC_STATUS_CLEANUP_REQUIRED;
}

static enum kernel_exec_status drain_attached_transaction(
    struct kernel_task *task)
{
    struct kernel_exec_transaction *transaction;
    enum kernel_exec_status status =
        kernel_task_exec_borrow(task, &transaction);

    if (status != KERNEL_EXEC_STATUS_OK) {
        return status;
    }
    if (transaction == 0) {
        return KERNEL_EXEC_STATUS_OK;
    }
    if (transaction->state == KERNEL_EXEC_TRANSACTION_PREPARED) {
        return KERNEL_EXEC_STATUS_STATE;
    }
    /* Retry backends that retained ownership after a previous commit. */
    KERNEL_SERVICE_SCOPE(service);
    status = kernel_exec_transaction_cleanup(transaction);
    if (status != KERNEL_EXEC_STATUS_OK) {
        return status;
    }
    return kernel_task_exec_finish(task, transaction);
}

static enum exec_capture_status grow_allocation(
    struct kernel_exec_transaction *transaction,
    void *old_pointer,
    size_t size,
    void **new_pointer,
    int64_t *linux_result)
{
    size_t embedded = old_pointer==transaction->inline_args ? sizeof(transaction->inline_args) :
        old_pointer==transaction->inline_env ? sizeof(transaction->inline_env) :
        old_pointer==transaction->inline_bytes ? sizeof(transaction->inline_bytes) : 0;
    enum kernel_heap_status status;
    if (embedded) {
        void *allocated=NULL;
        status = kernel_heap_allocate(transaction->heap, size, &allocated);
        if (!status) {
            memcpy(allocated, old_pointer, embedded);
            *new_pointer=allocated;
        }
    } else {
        status = kernel_heap_resize(transaction->heap, old_pointer, size, new_pointer);
    }
    if (status == KERNEL_HEAP_STATUS_OK) {
        return EXEC_CAPTURE_OK;
    }
    if (status == KERNEL_HEAP_STATUS_EMPTY) {
        *linux_result = -KERNEL_ENOMEM;
        return EXEC_CAPTURE_LINUX_ERROR;
    }
    return EXEC_CAPTURE_STATE;
}

static enum exec_capture_status reserve_string_space(
    struct kernel_exec_transaction *transaction,
    int64_t *linux_result)
{
    size_t capacity;
    char *resized = transaction->string_bytes;
    enum exec_capture_status status;

    if (transaction->string_size >= transaction->string_limit) {
        *linux_result = -KERNEL_E2BIG;
        return EXEC_CAPTURE_LINUX_ERROR;
    }
    if (transaction->string_size < transaction->string_capacity) {
        return EXEC_CAPTURE_OK;
    }
    capacity = transaction->string_capacity == 0U
                   ? KERNEL_EXEC_INITIAL_STRING_CAPACITY
                   : transaction->string_capacity * 2U;
    if (capacity > transaction->string_limit) {
        capacity = transaction->string_limit;
    }
    status = grow_allocation(transaction,
                             transaction->string_bytes,
                             capacity,
                             (void **)&resized,
                             linux_result);
    if (status == EXEC_CAPTURE_OK) {
        transaction->string_bytes = resized;
        transaction->string_capacity = capacity;
    }
    return status;
}

static enum exec_capture_status reserve_vector_slot(
    struct kernel_exec_transaction *transaction,
    struct kernel_exec_string **strings,
    size_t count,
    size_t *capacity,
    int64_t *linux_result)
{
    struct kernel_exec_string *resized = *strings;
    size_t new_capacity;
    enum exec_capture_status status;

    if (count < *capacity) {
        return EXEC_CAPTURE_OK;
    }
    if (count >= transaction->vector_limit) {
        *linux_result = -KERNEL_E2BIG;
        return EXEC_CAPTURE_LINUX_ERROR;
    }
    new_capacity = *capacity == 0U
                       ? KERNEL_EXEC_INITIAL_VECTOR_CAPACITY
                       : *capacity * 2U;
    if (new_capacity > transaction->vector_limit) {
        new_capacity = transaction->vector_limit;
    }
    status = grow_allocation(transaction,
                             *strings,
                             new_capacity * sizeof(*resized),
                             (void **)&resized,
                             linux_result);
    if (status == EXEC_CAPTURE_OK) {
        *strings = resized;
        *capacity = new_capacity;
    }
    return status;
}

static enum exec_capture_status append_user_string(
    struct kernel_exec_transaction *transaction,
    struct kernel_mm *mm,
    uint64_t user_string,
    struct kernel_exec_string *string,
    int64_t *linux_result)
{
    size_t start = transaction->string_size;

    for (;;) {
        size_t length;
        size_t available;
        uint64_t source_offset =
            (uint64_t)(transaction->string_size - start);
        enum kernel_uaccess_status access_status;
        enum exec_capture_status capture_status =
            reserve_string_space(transaction, linux_result);

        if (capture_status != EXEC_CAPTURE_OK) {
            return capture_status;
        }
        available = transaction->string_capacity - transaction->string_size;
        if (available > KERNEL_EXEC_STRING_LIMIT - source_offset)
            available = KERNEL_EXEC_STRING_LIMIT - source_offset;
        if (source_offset > UINT64_MAX - user_string) {
            *linux_result = -KERNEL_EFAULT;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        access_status = kernel_copy_string_from_user(
            mm,
            transaction->string_bytes + transaction->string_size,
            user_string + source_offset,
            available,
            &length);
        if (access_status == KERNEL_UACCESS_STATUS_OK) {
            transaction->string_size += length + 1U;
            string->bytes = (const char *)(uintptr_t)(start + 1U);
            string->length = transaction->string_size - start - 1U;
            return EXEC_CAPTURE_OK;
        }
        if (access_status == KERNEL_UACCESS_STATUS_TOO_LONG) {
            transaction->string_size += length;
            if (transaction->string_size >= transaction->string_limit ||
                transaction->string_size - start >= KERNEL_EXEC_STRING_LIMIT) {
                *linux_result = -KERNEL_E2BIG;
                return EXEC_CAPTURE_LINUX_ERROR;
            }
            continue;
        }
        if (access_status == KERNEL_UACCESS_STATUS_FAULT) {
            *linux_result = -KERNEL_EFAULT;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        return EXEC_CAPTURE_STATE;
    }
}

/* Snapshot both pointer vectors before copying strings, so their stack cost
 * is known even for a large vector containing only empty strings. */
static enum exec_capture_status capture_vector(
    struct kernel_exec_transaction *transaction,
    struct kernel_mm *mm,
    uint64_t user_vector,
    int arguments,
    int64_t *linux_result)
{
    struct kernel_exec_string **strings = arguments
        ? &transaction->arguments
        : &transaction->environment;
    size_t *count = arguments ? &transaction->argument_count
                              : &transaction->environment_count;
    size_t *capacity = arguments ? &transaction->argument_capacity
                                 : &transaction->environment_capacity;
    size_t index;

    if (user_vector == 0U) {
        enum exec_capture_status capture_status;

        if (!arguments) {
            return EXEC_CAPTURE_OK;
        }
        capture_status = reserve_vector_slot(transaction,
                                             strings,
                                             *count,
                                             capacity,
                                             linux_result);
        if (capture_status != EXEC_CAPTURE_OK) {
            return capture_status;
        }
        (*strings)[0].bytes = 0;
        (*strings)[0].length = 0U;
        *count = 1U;
        return EXEC_CAPTURE_OK;
    }
    for (index = 0U;; index++) {
        uint64_t user_string;
        size_t copied = 0U;
        enum kernel_uaccess_status access_status;
        enum exec_capture_status capture_status;

        if (user_vector > UINT64_MAX - index * sizeof(uint64_t)) {
            *linux_result = -KERNEL_EFAULT;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        access_status = kernel_copy_from_user(
            mm,
            &user_string,
            user_vector + index * sizeof(uint64_t),
            sizeof(user_string),
            &copied);
        if (access_status == KERNEL_UACCESS_STATUS_FAULT) {
            *linux_result = -KERNEL_EFAULT;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        if (access_status != KERNEL_UACCESS_STATUS_OK ||
            copied != sizeof(user_string)) {
            return EXEC_CAPTURE_STATE;
        }
        if (user_string == 0U) {
            if (arguments && index == 0U) {
                return capture_vector(transaction,
                                      mm,
                                      0U,
                                      1,
                                      linux_result);
            }
            return EXEC_CAPTURE_OK;
        }
        if (transaction->argument_count + transaction->environment_count >=
            transaction->vector_limit) {
            *linux_result = -KERNEL_E2BIG;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        capture_status = reserve_vector_slot(transaction, strings, *count,
                                             capacity, linux_result);
        if (capture_status != EXEC_CAPTURE_OK) return capture_status;
        (*strings)[*count].bytes = (const char *)(uintptr_t)user_string;
        (*strings)[*count].length = 0U;
        (*count)++;
    }
}

static void resolve_staged_strings(struct kernel_exec_string *strings,
                                   size_t count,
                                   const char *bytes)
{
    size_t index;

    for (index = 0U; index < count; index++) {
        uintptr_t encoded = (uintptr_t)strings[index].bytes;

        strings[index].bytes = bytes + encoded - 1U;
    }
}

static enum exec_capture_status append_kernel_string(
    struct kernel_exec_transaction *transaction, const char *value,
    struct kernel_exec_string *result, int64_t *error)
{
    size_t start = transaction->string_size;
    do {
        enum exec_capture_status status = reserve_string_space(transaction, error);
        if (status != EXEC_CAPTURE_OK) return status;
        transaction->string_bytes[transaction->string_size++] = *value;
    } while (*value++);
    result->bytes = (const char *)(uintptr_t)(start + 1U);
    result->length = transaction->string_size - start - 1U;
    return EXEC_CAPTURE_OK;
}

static enum exec_capture_status capture_strings(
    struct kernel_exec_transaction *transaction, struct kernel_mm *mm,
    struct kernel_exec_string *strings, size_t count, int64_t *error)
{
    while (count) {
        struct kernel_exec_string *string = &strings[--count];
        uint64_t address = (uint64_t)(uintptr_t)string->bytes;
        enum exec_capture_status status = address
            ? append_user_string(transaction, mm, address, string, error)
            : append_kernel_string(transaction, "", string, error);
        if (status != EXEC_CAPTURE_OK) return status;
    }
    return EXEC_CAPTURE_OK;
}

static void discard_arg_zero(struct kernel_exec_transaction *transaction)
{
    struct kernel_exec_string first = transaction->arguments[0];
    uintptr_t encoded = (uintptr_t)first.bytes;
    transaction->argument_count--;
    memmove(transaction->arguments, transaction->arguments + 1,
            transaction->argument_count * sizeof(first));
    size_t start = encoded - 1U, length = first.length + 1U;
    memmove(transaction->string_bytes + start,
            transaction->string_bytes + start + length,
            transaction->string_size - start - length);
    transaction->string_size -= length;
    for (unsigned vector = 0; vector < 2; vector++) {
        struct kernel_exec_string *strings = vector ? transaction->environment : transaction->arguments;
        size_t count = vector ? transaction->environment_count : transaction->argument_count;
        for (size_t i = 0; i < count; i++) {
            uintptr_t offset = (uintptr_t)strings[i].bytes;
            if (offset > encoded)
                strings[i].bytes = (const char *)(offset - length);
        }
    }
}

/* 只消费首行的 256 字节；解释器路径不得截断，可选参数保持一个 argv。 */
static enum exec_capture_status expand_scripts(
    struct kernel_exec_transaction *transaction, const struct kernel_fs_context *fs,
    int path_inaccessible, int64_t *error)
{
    KERNEL_FS_PATHS(fs_paths, fs);
    char header[256], next_path[256];
    const char *script_path = transaction->original_path;
    for (unsigned depth = 0;; depth++) {
        /* 最后一次 handler 仍可返回格式/路径错误；仅在再次分派前拒绝。 */
        if (depth > 5) {
            *error = -KERNEL_ELOOP;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        size_t read = 0;
        memset(header, 0, sizeof(header));
        if (kernel_open_file_pread(transaction->executable_file, 0, header,
                                   sizeof(header), &read) != 0) {
            *error = -KERNEL_EIO;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        if (header[0] != '#' || header[1] != '!') return EXEC_CAPTURE_OK;
        size_t end = 0;
        while (end < sizeof(header) && header[end] && header[end] != '\n') end++;
        if (end == sizeof(header) || header[end] != '\n') {
            size_t name = 2;
            while (name < sizeof(header) && (header[name] == ' ' || header[name] == '\t')) name++;
            size_t stop = name;
            while (stop < sizeof(header) && header[stop] && header[stop] != ' ' && header[stop] != '\t') stop++;
            if (name == sizeof(header) || stop == sizeof(header)) {
                *error = -KERNEL_ENOEXEC;
                return EXEC_CAPTURE_LINUX_ERROR;
            }
            end = sizeof(header) - 1;
        }
        while (end > 2 && (header[end - 1] == ' ' || header[end - 1] == '\t')) end--;
        header[end] = 0;
        char *name = header + 2;
        while (*name == ' ' || *name == '\t') name++;
        if (!*name) {
            *error = -KERNEL_ENOEXEC;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        char *arg = name;
        while (*arg && *arg != ' ' && *arg != '\t') arg++;
        int has_argument = *arg != 0;
        if (has_argument) {
            *arg++ = 0;
            while (*arg == ' ' || *arg == '\t') arg++;
        }
        /* ELF 已映射文件；脚本解释器还要按这个 fd 名重新打开脚本。 */
        if (path_inaccessible) {
            *error = -KERNEL_ENOENT;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        size_t extra = has_argument ? 3U : 2U;
        discard_arg_zero(transaction);
        for (size_t i = 0; i < extra; i++) {
            enum exec_capture_status status = reserve_vector_slot(transaction,
                &transaction->arguments, transaction->argument_count + i,
                &transaction->argument_capacity, error);
            if (status != EXEC_CAPTURE_OK) return status;
        }
        memmove(transaction->arguments + extra, transaction->arguments,
                transaction->argument_count * sizeof(*transaction->arguments));
        transaction->argument_count += extra;
        const char *values[3] = {name, has_argument ? arg : script_path, script_path};
        for (size_t i = 0; i < extra; i++) {
            enum exec_capture_status status = append_kernel_string(transaction,
                values[i], &transaction->arguments[i], error);
            if (status != EXEC_CAPTURE_OK) return status;
        }
        /* 当前脚本 OFD 先释放；失败保留事务 owner，不覆盖清理对象。 */
        if (kernel_open_file_release(&transaction->executable_file) != KERNEL_OPEN_FILE_STATUS_OK) {
            *error = -KERNEL_EIO;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        int path_result;
        if (kernel_open_file_create_at(transaction->heap,
                fs_paths.cwd, fs_paths.root, name,
                &(const struct kernel_vfs_open_request){.flags=KERNEL_VFS_OPEN_FOLLOW | KERNEL_VFS_OPEN_EXECUTABLE}, &transaction->executable_file, NULL,
                &path_result) != KERNEL_OPEN_FILE_STATUS_OK)
            return EXEC_CAPTURE_STATE;
        if (path_result) {
            *error = path_result;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        memcpy(next_path, name, strlen(name) + 1);
        script_path = next_path;
    }
}

static enum kernel_exec_status finish_prepare_failure(
    struct kernel_task *task,
    struct kernel_exec_transaction *transaction,
    int64_t failure,
    int64_t *linux_result)
{
    kernel_task_exec_abort(task,transaction);
    enum kernel_exec_status cleanup_status =
        kernel_exec_transaction_cleanup(transaction);

    *linux_result = failure;
    if (cleanup_status == KERNEL_EXEC_STATUS_OK) {
        (void)kernel_task_exec_finish(task, transaction);
    }
    return KERNEL_EXEC_STATUS_OK;
}

static enum kernel_exec_status finish_prepare_state(
    struct kernel_task *task,
    struct kernel_exec_transaction *transaction)
{
    kernel_task_exec_abort(task,transaction);
    enum kernel_exec_status cleanup_status =
        kernel_exec_transaction_cleanup(transaction);

    if (cleanup_status == KERNEL_EXEC_STATUS_OK) {
        (void)kernel_task_exec_finish(task, transaction);
    }
    return KERNEL_EXEC_STATUS_STATE;
}

enum kernel_exec_status kernel_execve_prepare(
    struct kernel_task *task,
    uint64_t user_filename,
    uint64_t user_argv,
    uint64_t user_envp,
    int64_t *linux_result)
{
    return kernel_execveat_prepare(task, KERNEL_FS_AT_FDCWD,
        user_filename, user_argv, user_envp, 0, linux_result);
}

/* 只生成 Linux 向解释器/AT_EXECFN 暴露的名字，文件打开从不解析此名字。 */
static size_t prepend_fd_name(char *path, size_t length, int32_t dirfd)
{
    char prefix[KERNEL_EXEC_FD_NAME_PREFIX], digits[10];
    size_t used = 8, count = 0;
    uint32_t value = (uint32_t)dirfd;
    memcpy(prefix, "/dev/fd/", used);
    do {
        digits[count++] = (char)('0' + value % 10U);
        value /= 10U;
    } while (value);
    while (count) prefix[used++] = digits[--count];
    if (length) prefix[used++] = '/';
    memmove(path + used, path, length + 1);
    memcpy(path, prefix, used);
    return length + used;
}

static enum exec_capture_status open_executable_at(
    struct kernel_exec_transaction *transaction, struct kernel_files *files,
    const struct kernel_fs_paths *paths, int32_t dirfd, uint32_t flags,
    int *path_inaccessible, int64_t *error)
{
    const char *name = transaction->original_path;
    struct kernel_vfs_path *start = name[0] == '/' ? paths->root : paths->cwd;
    uint32_t fd_flags = 0;
    int result;
    enum kernel_open_file_status status;

    if (name[0] != '/' && dirfd != KERNEL_FS_AT_FDCWD) {
        if (kernel_files_pin_exec(files, dirfd, &transaction->path_file,
                &fd_flags, error) != KERNEL_FILES_STATUS_OK)
            return EXEC_CAPTURE_STATE;
        if (*error) return EXEC_CAPTURE_LINUX_ERROR;
        start = kernel_open_file_path(transaction->path_file);
        if (name[0] && (kernel_open_file_mode(transaction->path_file) &
                KERNEL_VFS_S_IFMT) != KERNEL_VFS_S_IFDIR) {
            *error = -KERNEL_ENOTDIR;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        if (!start) {
            *error = -KERNEL_EACCES;
            return EXEC_CAPTURE_LINUX_ERROR;
        }
        *path_inaccessible = !!(fd_flags & 1U);
    }
    if (!name[0]) {
        status = kernel_open_file_create_executable_path(transaction->heap,
            start, &transaction->executable_file, &result);
    } else {
        struct kernel_vfs_open_request request = {
            .flags = KERNEL_VFS_OPEN_EXECUTABLE |
                ((flags & KERNEL_FILES_AT_SYMLINK_NOFOLLOW) ? 0 : KERNEL_VFS_OPEN_FOLLOW),
        };
        status = kernel_open_file_create_at(transaction->heap, start,
            paths->root, name, &request, &transaction->executable_file,
            NULL, &result);
    }
    if (status != KERNEL_OPEN_FILE_STATUS_OK) return EXEC_CAPTURE_STATE;
    if (result) {
        *error = result;
        return EXEC_CAPTURE_LINUX_ERROR;
    }
    if (transaction->path_file &&
        kernel_open_file_release(&transaction->path_file) != KERNEL_OPEN_FILE_STATUS_OK) {
        *error = -KERNEL_EIO;
        return EXEC_CAPTURE_LINUX_ERROR;
    }
    return EXEC_CAPTURE_OK;
}

enum kernel_exec_status kernel_execveat_prepare(
    struct kernel_task *task,
    int32_t dirfd,
    uint64_t user_filename,
    uint64_t user_argv,
    uint64_t user_envp,
    uint32_t flags,
    int64_t *linux_result)
{
    struct kernel_mm *mm;
    struct kernel_files *files;
    const struct kernel_fs_context *fs;
    struct kernel_exec_transaction *transaction;
    const char *interpreter_path;
    size_t interpreter_length;
    struct kernel_exec_image_request image_request={0};
    size_t filename_length;
    int path_result;
    int path_inaccessible = 0;
    enum kernel_exec_image_status image_status;
    enum kernel_heap_status heap_status;
    enum kernel_uaccess_status access_status;
    enum exec_capture_status capture_status;
    enum kernel_exec_status exec_status;

    if (task == 0 || linux_result == 0) {
        return KERNEL_EXEC_STATUS_INVALID_ARGUMENT;
    }
    exec_status = drain_attached_transaction(task);
    if (exec_status != KERNEL_EXEC_STATUS_OK) {
        return KERNEL_EXEC_STATUS_STATE;
    }
    if (kernel_task_mm_borrow_mutable(task, &mm) !=
            KERNEL_TASK_STATUS_OK ||
        kernel_task_files_borrow(task, &files) != KERNEL_TASK_STATUS_OK ||
        kernel_task_fs_context_borrow(task, &fs) != KERNEL_TASK_STATUS_OK) {
        *linux_result = -KERNEL_ENODEV;
        return KERNEL_EXEC_STATUS_OK;
    }
    heap_status = kernel_heap_allocate_zeroed(files->heap,
                                              1U,
                                              sizeof(*transaction),
                                              (void **)&transaction);
    if (heap_status == KERNEL_HEAP_STATUS_EMPTY) {
        *linux_result = -KERNEL_ENOMEM;
        return KERNEL_EXEC_STATUS_OK;
    }
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return KERNEL_EXEC_STATUS_STATE;
    }
    transaction->heap = files->heap;
    __atomic_store_n(&transaction->state,KERNEL_EXEC_TRANSACTION_PREPARING,__ATOMIC_RELEASE);
    if (kernel_task_exec_attach(task, transaction) !=
        KERNEL_EXEC_STATUS_OK) {
        kernel_heap_release(files->heap, transaction);
        return KERNEL_EXEC_STATUS_STATE;
    }
    /* 只有dirfd命名可能添加前缀；普通exec保留原有路径容量。 */
    heap_status = kernel_heap_allocate(transaction->heap,
                                       KERNEL_FS_PATH_MAX +
                                           (dirfd == KERNEL_FS_AT_FDCWD ? 0U : KERNEL_EXEC_FD_NAME_PREFIX),
                                       (void **)&transaction->original_path);
    if (heap_status != KERNEL_HEAP_STATUS_OK) {
        return heap_status == KERNEL_HEAP_STATUS_EMPTY
                   ? finish_prepare_failure(task,
                                            transaction,
                                            -KERNEL_ENOMEM,
                                            linux_result)
                   : finish_prepare_state(task, transaction);
    }
    access_status = kernel_copy_string_from_user(
        mm,
        transaction->original_path,
        user_filename,
        KERNEL_FS_PATH_MAX,
        &filename_length);
    /* Linux 先导入名字，但 NPROC 和 open_execat flags 错误先于名字错误返回。 */
    int nproc=kernel_nproc_exec(task);
    if(nproc)return finish_prepare_failure(task,transaction,nproc,linux_result);
    if (flags & ~(KERNEL_FILES_AT_EMPTY_PATH | KERNEL_FILES_AT_SYMLINK_NOFOLLOW))
        return finish_prepare_failure(task, transaction, -KERNEL_EINVAL, linux_result);
    if (access_status == KERNEL_UACCESS_STATUS_FAULT) {
        return finish_prepare_failure(task,
                                      transaction,
                                      -KERNEL_EFAULT,
                                      linux_result);
    }
    if (access_status == KERNEL_UACCESS_STATUS_TOO_LONG) {
        return finish_prepare_failure(task,
                                      transaction,
                                      -KERNEL_ENAMETOOLONG,
                                      linux_result);
    }
    if (access_status != KERNEL_UACCESS_STATUS_OK) {
        return finish_prepare_state(task, transaction);
    }
    if (!filename_length && !(flags & KERNEL_FILES_AT_EMPTY_PATH))
        return finish_prepare_failure(task, transaction, -KERNEL_ENOENT, linux_result);
    transaction->unsafe_fs=kernel_fs_context_exec_begin(fs,task);
    if (!transaction->unsafe_fs) transaction->exec_fs=fs;
    KERNEL_FS_PATHS(fs_paths, fs);
    capture_status = open_executable_at(transaction, files, &fs_paths, dirfd,
        flags, &path_inaccessible, linux_result);
    if (capture_status == EXEC_CAPTURE_LINUX_ERROR)
        return finish_prepare_failure(task, transaction, *linux_result, linux_result);
    if (capture_status != EXEC_CAPTURE_OK) return finish_prepare_state(task, transaction);
    int comm_from_dentry = !filename_length;
    if (!comm_from_dentry) {
        const char *base = transaction->original_path;
        for (const char *it = base; *it; it++) if (*it == '/') base = it + 1;
        size_t length = 0;
        while (length < sizeof(transaction->comm) - 1U && base[length]) length++;
        memcpy(transaction->comm, base, length);
        transaction->comm[length] = 0;
    }
    if (dirfd != KERNEL_FS_AT_FDCWD && transaction->original_path[0] != '/')
        filename_length = prepend_fd_name(transaction->original_path, filename_length, dirfd);
    struct kernel_rlimit64 stack_limit;
    if (kernel_task_get_rlimit(task, KERNEL_RLIMIT_STACK, &stack_limit) !=
        KERNEL_TASK_STATUS_OK) return finish_prepare_state(task, transaction);
    image_request.stack_limit = stack_limit.current;
    image_request.stack_limit_valid = 1U;
    size_t argument_limit = kernel_exec_argument_limit(stack_limit.current);
    transaction->vector_limit = argument_limit / sizeof(uint64_t);
    transaction->arguments=transaction->inline_args;
    transaction->argument_capacity=sizeof(transaction->inline_args)/sizeof(*transaction->arguments);
    transaction->environment=transaction->inline_env;
    transaction->environment_capacity=sizeof(transaction->inline_env)/sizeof(*transaction->environment);
    capture_status = capture_vector(transaction,
                                    mm,
                                    user_argv,
                                    1,
                                    linux_result);
    if (capture_status == EXEC_CAPTURE_LINUX_ERROR) {
        return finish_prepare_failure(task,
                                      transaction,
                                      *linux_result,
                                      linux_result);
    }
    if (capture_status != EXEC_CAPTURE_OK) {
        return finish_prepare_state(task, transaction);
    }
    capture_status = capture_vector(transaction,
                                    mm,
                                    user_envp,
                                    0,
                                    linux_result);
    if (capture_status == EXEC_CAPTURE_LINUX_ERROR) {
        return finish_prepare_failure(task,
                                      transaction,
                                      *linux_result,
                                      linux_result);
    }
    if (capture_status != EXEC_CAPTURE_OK) {
        return finish_prepare_state(task, transaction);
    }
    size_t pointer_bytes = (transaction->argument_count +
                            transaction->environment_count) * sizeof(uint64_t);
    if (pointer_bytes >= argument_limit ||
        filename_length + 1U >= argument_limit - pointer_bytes)
        return finish_prepare_failure(task, transaction, -KERNEL_E2BIG, linux_result);
    image_request.string_limit = argument_limit - pointer_bytes;
    transaction->string_limit = image_request.string_limit - filename_length - 1U;
    transaction->string_bytes=transaction->inline_bytes;
    transaction->string_capacity=sizeof(transaction->inline_bytes);
    if (transaction->string_capacity>transaction->string_limit)
        transaction->string_capacity=transaction->string_limit;
    capture_status = capture_strings(transaction, mm, transaction->environment,
                                     transaction->environment_count, linux_result);
    if (capture_status == EXEC_CAPTURE_OK)
        capture_status = capture_strings(transaction, mm, transaction->arguments,
                                         transaction->argument_count, linux_result);
    if (capture_status == EXEC_CAPTURE_LINUX_ERROR)
        return finish_prepare_failure(task, transaction, *linux_result, linux_result);
    if (capture_status != EXEC_CAPTURE_OK) return finish_prepare_state(task, transaction);
    capture_status = expand_scripts(transaction, fs, path_inaccessible, linux_result);
    if (capture_status == EXEC_CAPTURE_LINUX_ERROR)
        return finish_prepare_failure(task, transaction, *linux_result, linux_result);
    if (capture_status != EXEC_CAPTURE_OK)
        return finish_prepare_state(task, transaction);
    /* Empty-path exec names the script interpreter after shebang expansion;
     * a PT_INTERP loader does not replace this executable identity. */
    if (comm_from_dentry) {
        struct kernel_vfs_path *path = kernel_open_file_path(transaction->executable_file);
        if (!path || kernel_vfs_path_copy_name(path, transaction->comm, sizeof(transaction->comm)))
            __builtin_trap();
    }
    {
        enum kernel_elf64_source_status source_status =
            kernel_elf64_source_create(transaction->heap,
                                       &transaction->executable_file,
                                       BOAROS_PAGE_SIZE,
                                       ARCH_ELF_MACHINE,
                                       &transaction->executable_source);

        if (source_status != KERNEL_ELF64_SOURCE_STATUS_OK) {
            if (source_status == KERNEL_ELF64_SOURCE_STATUS_NO_MEMORY) {
                return finish_prepare_failure(task,
                                              transaction,
                                              -KERNEL_ENOMEM,
                                              linux_result);
            }
            if (source_status == KERNEL_ELF64_SOURCE_STATUS_IO) {
                return finish_prepare_failure(task,
                                              transaction,
                                              -KERNEL_EIO,
                                              linux_result);
            }
            return finish_prepare_failure(task,
                                          transaction,
                                          -KERNEL_ENOEXEC,
                                          linux_result);
        }
    }
    interpreter_path = kernel_elf64_source_interpreter(
        transaction->executable_source,
        &interpreter_length);
    if (interpreter_path != 0) {
        if (kernel_open_file_create_at(transaction->heap,
                fs_paths.cwd, fs_paths.root,
                interpreter_path, &(const struct kernel_vfs_open_request){.flags=KERNEL_VFS_OPEN_FOLLOW | KERNEL_VFS_OPEN_EXECUTABLE},
                &transaction->interpreter_file, NULL, &path_result) != KERNEL_OPEN_FILE_STATUS_OK)
            return finish_prepare_state(task, transaction);
        if (path_result != 0) {
            return finish_prepare_failure(task,
                                          transaction,
                                          path_result,
                                          linux_result);
        }
        {
            enum kernel_elf64_source_status source_status =
                kernel_elf64_source_create_interpreter(transaction->heap,
                                           &transaction->interpreter_file,
                                           BOAROS_PAGE_SIZE,
                                           ARCH_ELF_MACHINE,
                                           &transaction->interpreter_source);

            if (source_status != KERNEL_ELF64_SOURCE_STATUS_OK) {
                int64_t interpreter_error = -KERNEL_ELIBBAD;

                if (source_status == KERNEL_ELF64_SOURCE_STATUS_NO_MEMORY) {
                    interpreter_error = -KERNEL_ENOMEM;
                } else if (source_status == KERNEL_ELF64_SOURCE_STATUS_IO) {
                    interpreter_error = -KERNEL_EIO;
                }
                return finish_prepare_failure(task,
                                              transaction,
                                              interpreter_error,
                                              linux_result);
            }
            if (kernel_elf64_source_interpreter(transaction->interpreter_source,
                                                0) != 0) {
                return finish_prepare_failure(task,
                                              transaction,
                                              -KERNEL_ELIBBAD,
                                              linux_result);
            }
        }
    }
    resolve_staged_strings(transaction->arguments,
                           transaction->argument_count,
                           transaction->string_bytes);
    resolve_staged_strings(transaction->environment,
                           transaction->environment_count,
                           transaction->string_bytes);
    image_request.executable_source = transaction->executable_source;
    image_request.interpreter_source = transaction->interpreter_source;
    struct kernel_vfs_exec_metadata metadata;
    struct kernel_open_file_description *main_file=kernel_elf64_source_file(transaction->executable_source);
    path_result=kernel_vfs_exec_metadata((struct kernel_vfs_file *)kernel_open_file_vfs_borrow(main_file),&metadata,1);
    if (path_result) return finish_prepare_failure(task,transaction,path_result,linux_result);
    if (transaction->interpreter_source) {
        struct kernel_vfs_exec_metadata interpreter_metadata;
        struct kernel_open_file_description *interp=kernel_elf64_source_file(transaction->interpreter_source);
        path_result=kernel_vfs_exec_metadata((struct kernel_vfs_file *)kernel_open_file_vfs_borrow(interp),&interpreter_metadata,0);
        if (path_result) return finish_prepare_failure(task,transaction,path_result,linux_result);
        metadata.readable &= interpreter_metadata.readable;
    }
    const struct kernel_credentials *old=kernel_credentials_current();
    transaction->credentials=kernel_credentials_clone(transaction->heap,old);
    if (!transaction->credentials) return finish_prepare_failure(task,transaction,-KERNEL_ENOMEM,linux_result);
    path_result=kernel_exec_credentials_prepare(transaction->credentials,old,&metadata,
        transaction->unsafe_fs || kernel_ptrace_exec_unsafe(task),
        task->no_new_privs,&transaction->secureexec,&transaction->dumpable);
    if (path_result) return finish_prepare_failure(task,transaction,path_result,linux_result);
    transaction->exec_security=kernel_exec_security_create(transaction->heap,transaction->dumpable);
    if(!transaction->exec_security) return finish_prepare_failure(task,transaction,-KERNEL_ENOMEM,linux_result);
    image_request.uid=kernel_credentials_visible_id(transaction->credentials,transaction->credentials->uid,0);
    image_request.euid=kernel_credentials_visible_id(transaction->credentials,transaction->credentials->euid,0);
    image_request.gid=kernel_credentials_visible_id(transaction->credentials,transaction->credentials->gid,1);
    image_request.egid=kernel_credentials_visible_id(transaction->credentials,transaction->credentials->egid,1);
    image_request.secureexec=transaction->secureexec;
    transaction->personality = task->personality;
    /* Linux clears these flags when set-ID mode is honored, even when its ID
     * equals the current ID. An unreadable file alone is not a set-ID exec. */
    if (!metadata.nosuid && !task->no_new_privs &&
        ((metadata.mode & 04000U) || (metadata.mode & 02010U) == 02010U))
        transaction->personality &= ~KERNEL_PERSONALITY_CLEAR_ON_SETID;
    transaction->personality = kernel_personality_exec(transaction->personality);
    image_request.personality = transaction->personality;
    {
        if (kernel_task_memory_limits(task, &image_request.memory_limits) !=
            KERNEL_TASK_STATUS_OK)
            return finish_prepare_state(task, transaction);
        image_request.memory_limits_valid = 1U;
    }
    image_request.executable.bytes = transaction->original_path;
    image_request.executable.length = filename_length;
    image_request.arguments = transaction->arguments;
    image_request.argument_count = transaction->argument_count;
    image_request.environment = transaction->environment;
    image_request.environment_count = transaction->environment_count;
    image_status = kernel_exec_image_prepare(&image_request,
                                             transaction->heap,
                                             &transaction->image,
                                             linux_result);
    if (image_status == KERNEL_EXEC_IMAGE_STATUS_LINUX_ERROR) {
        return finish_prepare_failure(task,
                                      transaction,
                                      *linux_result,
                                      linux_result);
    }
    if (image_status != KERNEL_EXEC_IMAGE_STATUS_OK) {
        (void)finish_prepare_state(task, transaction);
        return image_status == KERNEL_EXEC_IMAGE_STATUS_CLEANUP_REQUIRED
                   ? KERNEL_EXEC_STATUS_CLEANUP_REQUIRED
                   : KERNEL_EXEC_STATUS_STATE;
    }
    __atomic_store_n(&transaction->state,KERNEL_EXEC_TRANSACTION_PREPARED,__ATOMIC_RELEASE);
    *linux_result = 0;
    return KERNEL_EXEC_STATUS_OK;
}
