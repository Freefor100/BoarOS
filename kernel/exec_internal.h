#ifndef BOAROS_KERNEL_EXEC_INTERNAL_H
#define BOAROS_KERNEL_EXEC_INTERNAL_H

#include <kernel/exec_image.h>
#include <kernel/elf64_source.h>
#include <kernel/mm.h>
#include <kernel/files.h>

#include <stddef.h>
#include <stdint.h>

struct kernel_heap;
struct kernel_task;
struct kernel_credentials;
struct kernel_vfs_exec_metadata;
int kernel_exec_credentials_prepare(struct kernel_credentials *,
    const struct kernel_credentials *, const struct kernel_vfs_exec_metadata *,
    unsigned unsafe_fs, unsigned no_new_privs, unsigned *secureexec, unsigned *dumpable);

enum kernel_exec_transaction_state {
    KERNEL_EXEC_TRANSACTION_PREPARING = 1,
    KERNEL_EXEC_TRANSACTION_PREPARED,
    KERNEL_EXEC_TRANSACTION_COMMITTED_CLEANUP,
    KERNEL_EXEC_TRANSACTION_ABORTED_CLEANUP,
    KERNEL_EXEC_TRANSACTION_EMPTY_CLEANUP,
};

struct kernel_exec_transaction {
    struct kernel_heap *heap;
    char *original_path;
    char comm[16];
    char *string_bytes;
    size_t string_size;
    size_t string_capacity;
    size_t string_limit;
    size_t vector_limit;
    struct kernel_exec_string *arguments;
    size_t argument_count;
    size_t argument_capacity;
    struct kernel_exec_string *environment;
    size_t environment_count;
    size_t environment_capacity;
    /* Until source creation succeeds, these are the retryable OFD owners. */
    struct kernel_open_file_description *executable_file;
    struct kernel_open_file_description *interpreter_file;
    /* A dirfd pin remains retryable if its final backend close fails. */
    struct kernel_open_file_description *path_file;
    struct kernel_elf64_source *executable_source;
    struct kernel_elf64_source *interpreter_source;
    struct kernel_exec_image image;
    struct kernel_mm retired_mm;
    struct kernel_files prepared_files, retired_files;
    /* Transaction is owned by this task through cleanup; no extra task ref. */
    struct kernel_task *cleanup_task;
    enum kernel_exec_transaction_state state;
    struct kernel_credentials *credentials;
    struct kernel_exec_security *exec_security;
    const struct kernel_fs_context *exec_fs;
    unsigned unsafe_fs, secureexec, dumpable;
    uint32_t personality;
    /* Initial vectors and strings share the transaction lifetime. */
    struct kernel_exec_string inline_args[4], inline_env[2];
    char inline_bytes[64];
};

enum kernel_exec_status kernel_exec_transaction_cleanup(
    struct kernel_exec_transaction *transaction);

static inline int kernel_exec_transaction_valid(
    const struct kernel_exec_transaction *transaction,
    const struct kernel_heap *heap)
{
    if (transaction == 0) {
        return 1;
    }
    if (heap == 0 || transaction->heap != heap ||
        transaction->state < KERNEL_EXEC_TRANSACTION_PREPARING ||
        transaction->state > KERNEL_EXEC_TRANSACTION_EMPTY_CLEANUP ||
        transaction->argument_count > transaction->argument_capacity ||
        transaction->environment_count >
            transaction->environment_capacity ||
        transaction->string_size > transaction->string_capacity) {
        return 0;
    }
    return 1;
}

enum kernel_exec_status kernel_task_exec_attach(
    struct kernel_task *task,
    struct kernel_exec_transaction *transaction);

enum kernel_exec_status kernel_task_exec_borrow(
    struct kernel_task *task,
    struct kernel_exec_transaction **transaction);

enum kernel_exec_status kernel_task_exec_finish(
    struct kernel_task *task,
    struct kernel_exec_transaction *transaction);
void kernel_task_exec_abort(struct kernel_task *,struct kernel_exec_transaction *);

#endif
