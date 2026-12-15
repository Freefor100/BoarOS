#include "private.h"
#include <kernel/io_uring.h>
#include <kernel/secretmem.h>
#include <arch/mmu.h>
#if defined(BOAROS_ARCH_AARCH64)
#include <arch/aarch64/features.h>
#endif

#include <kernel/errno.h>
#include <kernel/bpf.h>
#include <kernel/perf_metadata.h>
#include <kernel/sync.h>
#include <kernel/mm.h>
#include <kernel/files.h>
#include <kernel/open_file.h>
#include <kernel/socket.h>
#include <kernel/page.h>
#include <kernel/task.h>
#include <kernel/task_state.h>
#include <kernel/personality.h>
#include <kernel/uaccess.h>
#include <kernel/vfs.h>

#include <stddef.h>
#include <stdint.h>

#define LINUX_PROT_READ UINT64_C(0x1)
#define LINUX_PROT_WRITE UINT64_C(0x2)
#define LINUX_PROT_EXEC UINT64_C(0x4)
#define LINUX_PROT_BTI UINT64_C(0x10)
#define LINUX_PROT_MTE UINT64_C(0x20)
#define LINUX_PROT_GROWSDOWN UINT64_C(0x01000000)
#define LINUX_MAP_DROPPABLE UINT64_C(0x8)
#define LINUX_MAP_PRIVATE UINT64_C(0x2)
#define LINUX_MAP_SHARED UINT64_C(0x1)
#define LINUX_MAP_TYPE_MASK UINT64_C(0xf)
#define LINUX_MAP_SHARED_VALIDATE UINT64_C(0x3)
#define LINUX_MAP_FIXED UINT64_C(0x10)
#define LINUX_MAP_ANONYMOUS UINT64_C(0x20)
#define LINUX_MAP_GROWSDOWN UINT64_C(0x100)
#define LINUX_MAP_LOCKED UINT64_C(0x2000)
#define LINUX_MAP_HUGETLB UINT64_C(0x40000)
#define LINUX_MAP_HUGE_SHIFT 26U
#define LINUX_MAP_HUGE_MASK UINT64_C(0x3f)
#define LINUX_MAP_DENYWRITE UINT64_C(0x800)
#define LINUX_MAP_POPULATE UINT64_C(0x8000)
#define LINUX_MAP_NONBLOCK UINT64_C(0x10000)
#define LINUX_MAP_EXECUTABLE UINT64_C(0x1000)
#define LINUX_MAP_FIXED_NOREPLACE UINT64_C(0x100000)
/* Fixed Linux LEGACY_MAP_MASK also accepts huge-page size encoding bits even
 * without MAP_HUGETLB; they do not request huge pages on their own. */
#define LINUX_MAP_LEGACY_EXTRA UINT64_C(0x7c010000)
#define LINUX_MAP_KNOWN_FLAGS                                             \
    (LINUX_MAP_TYPE_MASK | LINUX_MAP_FIXED | LINUX_MAP_ANONYMOUS |       \
     LINUX_MAP_DENYWRITE | LINUX_MAP_EXECUTABLE | LINUX_MAP_NORESERVE |  \
     LINUX_MAP_POPULATE | LINUX_MAP_STACK | LINUX_MAP_GROWSDOWN |           \
     LINUX_MAP_FIXED_NOREPLACE | LINUX_MAP_LEGACY_EXTRA | LINUX_MAP_LOCKED)
#define LINUX_MAP_NORESERVE UINT64_C(0x4000)
#define LINUX_MAP_STACK UINT64_C(0x20000)

enum kernel_syscall_status syscall_handle_brk(
    struct kernel_task *caller,
    uint64_t requested,
    struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    uint64_t program_break;

    if (kernel_task_mm_borrow_mutable(caller, &mm) !=
            KERNEL_TASK_STATUS_OK ||
        kernel_mm_brk(mm, requested, &program_break) !=
            KERNEL_MM_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = (int64_t)program_break;
    return KERNEL_SYSCALL_STATUS_OK;
}

static int valid_linux_user_protections(uint64_t protections, uint64_t additional)
{
    uint64_t unsupported = protections & ~(LINUX_PROT_READ | LINUX_PROT_WRITE | LINUX_PROT_EXEC | additional);
#if defined(BOAROS_ARCH_AARCH64)
    if (unsupported) {
        uint64_t caps = aarch64_user_hwcap2();
        if (caps & AARCH64_HWCAP2_BTI) unsupported &= ~LINUX_PROT_BTI;
        if (caps & AARCH64_HWCAP2_MTE) unsupported &= ~LINUX_PROT_MTE;
    }
#endif
    return unsupported == 0;
}

static uint32_t mm_permissions_from_linux(uint64_t protections)
{
    uint32_t permissions = 0U;

    if ((protections & LINUX_PROT_READ) != 0U) {
        permissions |= KERNEL_MM_READ;
    }
    if ((protections & LINUX_PROT_WRITE) != 0U) {
        permissions |= KERNEL_MM_WRITE;
    }
    if ((protections & LINUX_PROT_EXEC) != 0U) {
        permissions |= KERNEL_MM_EXECUTE;
    }
#if defined(BOAROS_ARCH_AARCH64)
    if (protections & LINUX_PROT_BTI) permissions |= KERNEL_MM_BTI;
    if (protections & LINUX_PROT_MTE) permissions |= KERNEL_MM_MTE;
#endif
    return permissions;
}

static int64_t mmap_error(enum kernel_mm_status status)
{
    if (status == KERNEL_MM_STATUS_ACCESS) return -KERNEL_EACCES;
    if (status == KERNEL_MM_STATUS_LOCK_PERMISSION || status == KERNEL_MM_STATUS_SEALED) return -KERNEL_EPERM;
    if (status == KERNEL_MM_STATUS_LOCK_LIMIT) return -KERNEL_EAGAIN;
    if (status == KERNEL_MM_STATUS_NO_MEMORY) {
        return -KERNEL_ENOMEM;
    }
    if (status == KERNEL_MM_STATUS_CONFLICT) {
        return -KERNEL_EEXIST;
    }
    return -KERNEL_EINVAL;
}

#if defined(BOAROS_ARCH_AARCH64)
enum kernel_syscall_status syscall_handle_map_shadow_stack(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    enum { SHADOW_STACK_SET_TOKEN = 1U, SHADOW_STACK_SET_MARKER = 2U };
    uint64_t hint = request->arguments[0], size = request->arguments[1];
    uint32_t flags = (uint32_t)request->arguments[2];
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (!aarch64_mmu_gcs_available()) {
        decoded->value = -KERNEL_EOPNOTSUPP;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if ((flags & ~(SHADOW_STACK_SET_TOKEN | SHADOW_STACK_SET_MARKER)) ||
        (hint & BOAROS_PAGE_MASK) || !size || size == 8 || (size & 7)) {
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (size > UINT64_MAX - BOAROS_PAGE_MASK) {
        decoded->value = -KERNEL_EOVERFLOW;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    uint64_t length = (size + BOAROS_PAGE_MASK) & ~BOAROS_PAGE_MASK;
    if (length >= ARCH_MMU_USER_LIMIT || hint > ARCH_MMU_USER_LIMIT - length) {
        decoded->value = -KERNEL_ENOMEM;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    uint64_t offset = UINT64_MAX;
    if (flags & SHADOW_STACK_SET_TOKEN)
        offset = size - ((flags & SHADOW_STACK_SET_MARKER) ? 16 : 8);
    struct kernel_mm *mm;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    uint64_t address;
    enum kernel_mm_status status = kernel_mm_map_shadow_stack(mm, hint, length, offset, &address);
    decoded->value = status ? mmap_error(status) : (int64_t)address;
    return KERNEL_SYSCALL_STATUS_OK;
}
#endif

static int packet_mmap_page(struct kernel_open_file_description *file,
    uint64_t offset,int writable,uint64_t *physical)
{
    (void)writable;
    return kernel_socket_packet_ring_mmap_page(kernel_open_file_socket(file),offset,physical);
}

enum kernel_syscall_status syscall_handle_mmap(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_files *files;
    struct kernel_mm *mm;
    struct kernel_open_file_description *file = 0;
    uint64_t protections = request->arguments[2];
    uint64_t flags = request->arguments[3];
    uint64_t mapped_address, mapped_length=request->arguments[1];
    uint32_t mm_flags = 0U;
    int64_t linux_result;
    enum kernel_mm_status status;
    enum kernel_task_status task_status;
    int populated = 0;
    const int prefault = (flags & (LINUX_MAP_POPULATE | LINUX_MAP_NONBLOCK)) == LINUX_MAP_POPULATE;

    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
#if defined(BOAROS_ARCH_AARCH64)
    /* Linux mmap ignores BTI on unsupported CPUs; mprotect rejects it. */
    if ((protections & LINUX_PROT_BTI) && !(aarch64_user_hwcap2() & AARCH64_HWCAP2_BTI))
        protections &= ~LINUX_PROT_BTI;
    if ((protections & LINUX_PROT_MTE) && !(aarch64_user_hwcap2() & AARCH64_HWCAP2_MTE))
        protections &= ~LINUX_PROT_MTE;
#endif
    if (!valid_linux_user_protections(protections, 0) ||
        ((flags & LINUX_MAP_FIXED) != 0U &&
         (flags & LINUX_MAP_FIXED_NOREPLACE) != 0U) ||
        (request->arguments[5] & BOAROS_PAGE_MASK) != 0U) {
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    uint64_t mapping_type = flags & LINUX_MAP_TYPE_MASK;
    int type_error = 0;
    if (mapping_type == LINUX_MAP_DROPPABLE) {
        if (!(flags & LINUX_MAP_ANONYMOUS) ||
            (flags & (LINUX_MAP_LOCKED | LINUX_MAP_HUGETLB | LINUX_MAP_GROWSDOWN)))
            type_error = -KERNEL_EINVAL;
    } else if (mapping_type != LINUX_MAP_PRIVATE && mapping_type != LINUX_MAP_SHARED &&
        (mapping_type != LINUX_MAP_SHARED_VALIDATE || (flags & LINUX_MAP_ANONYMOUS))) {
        type_error = -KERNEL_EINVAL;
    }
    if (!type_error && mapping_type == LINUX_MAP_SHARED_VALIDATE &&
        (flags & ~LINUX_MAP_KNOWN_FLAGS)) {
        type_error = -KERNEL_EOPNOTSUPP;
    }
    if ((flags & (LINUX_MAP_HUGETLB|LINUX_MAP_ANONYMOUS)) ==
        (LINUX_MAP_HUGETLB|LINUX_MAP_ANONYMOUS)) {
        unsigned shift=(flags>>LINUX_MAP_HUGE_SHIFT)&LINUX_MAP_HUGE_MASK;
        if ((shift && shift!=BOAROS_PAGE_SHIFT+ARCH_MMU_HUGE_ORDER) ||
            (request->arguments[5] & (ARCH_MMU_HUGE_SIZE-1)) ||
            (flags & LINUX_MAP_GROWSDOWN)) type_error=-KERNEL_EINVAL;
        mapped_length=(mapped_length+ARCH_MMU_HUGE_SIZE-1)&~(ARCH_MMU_HUGE_SIZE-1);
        if (!mapped_length) type_error=-KERNEL_EINVAL;
    } else if (!mapped_length) type_error=-KERNEL_EINVAL;
    else if (!type_error && (flags & LINUX_MAP_GROWSDOWN) &&
        (!(flags & LINUX_MAP_ANONYMOUS) || mapping_type != LINUX_MAP_PRIVATE))
        type_error=-KERNEL_EINVAL;
    /* Legacy mmap ignores extension flags; SHARED_VALIDATE rejects them. */
    if (mapping_type == LINUX_MAP_SHARED_VALIDATE)
        flags = (flags & ~LINUX_MAP_TYPE_MASK) | LINUX_MAP_SHARED;
    if ((flags & LINUX_MAP_FIXED) != 0U) {
        mm_flags = KERNEL_MM_MAP_FIXED;
    } else if ((flags & LINUX_MAP_FIXED_NOREPLACE) != 0U) {
        mm_flags = KERNEL_MM_MAP_FIXED_NOREPLACE;
    }
    if (mapping_type == LINUX_MAP_DROPPABLE) mm_flags |= KERNEL_MM_MAP_DROPPABLE;
    if (flags & LINUX_MAP_LOCKED) mm_flags |= KERNEL_MM_MAP_LOCKED;
    if (flags & LINUX_MAP_GROWSDOWN) mm_flags |= KERNEL_MM_MAP_GROWSDOWN;
    if ((flags & LINUX_MAP_TYPE_MASK) == LINUX_MAP_SHARED)
        mm_flags |= KERNEL_MM_MAP_SHARED;
    if (kernel_task_mm_borrow_mutable(caller, &mm) !=
        KERNEL_TASK_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    if ((flags & LINUX_MAP_ANONYMOUS) != 0U) {
        if (type_error) {
            decoded->value = type_error;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        if ((protections & LINUX_PROT_READ) &&
            (caller->personality & KERNEL_PERSONALITY_READ_IMPLIES_EXEC))
            protections |= LINUX_PROT_EXEC;
        /* Linux uses HUGETLB_ANONHUGE_INODE here, not the SHM_HUGETLB
         * creator that requires CAP_IPC_LOCK/hugetlb_shm_group membership. */
        if (flags & LINUX_MAP_HUGETLB)
            status=kernel_mm_mmap_hugetlb(mm,request->arguments[0],mapped_length,
                mm_permissions_from_linux(protections),mm_flags,
                (flags & LINUX_MAP_TYPE_MASK)==LINUX_MAP_SHARED,
                !!(flags & LINUX_MAP_NORESERVE),&mapped_address);
        else {
            int *population = prefault && !(mm_flags & (KERNEL_MM_MAP_FIXED |
                KERNEL_MM_MAP_FIXED_NOREPLACE | KERNEL_MM_MAP_SHARED | KERNEL_MM_MAP_GROWSDOWN))
                ? &populated : NULL;
            status = kernel_mm_mmap_anonymous_population(mm, request->arguments[0],
                request->arguments[1], mm_permissions_from_linux(protections),
                mm_flags, &mapped_address, population);
        }
        if (!status && __builtin_expect(kernel_bpf_events_active(
                (protections & LINUX_PROT_EXEC)?KERNEL_PERF_MMAP_EXEC:KERNEL_PERF_MMAP_DATA),0))
            kernel_perf_mmap_event(caller,mapped_address,(mapped_length+BOAROS_PAGE_MASK)&~BOAROS_PAGE_MASK,
                0,mm_permissions_from_linux(protections),flags,NULL);
    } else {
        task_status = kernel_task_files_borrow(caller, &files);
        if (task_status == KERNEL_TASK_STATUS_RESOURCE_UNAVAILABLE) {
            decoded->value = -KERNEL_EBADF;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        if (task_status != KERNEL_TASK_STATUS_OK ||
            kernel_files_pin_data(files,
                             (int64_t)request->arguments[4],
                             &file,
                             &linux_result) != KERNEL_FILES_STATUS_OK) {
            return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
        }
        if (linux_result != 0) {
            decoded->value = linux_result;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        if (type_error) {
            if (kernel_open_file_release(&file) != KERNEL_OPEN_FILE_STATUS_OK)
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            decoded->value = type_error;
            return KERNEL_SYSCALL_STATUS_OK;
        }
        int huge_file=kernel_vfs_node_hugetlb(kernel_open_file_node(file))!=NULL;
        status = huge_file ? KERNEL_MM_STATUS_OK : kernel_mm_validate_file_private_mapping(
            mm,
            request->arguments[0],
            request->arguments[1],
            request->arguments[5],
            mm_permissions_from_linux(protections),
            mm_flags);
        if (status != KERNEL_MM_STATUS_OK) {
            if (kernel_open_file_release(&file) !=
                KERNEL_OPEN_FILE_STATUS_OK) {
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            }
        } else {
            const struct kernel_vfs_file *source=kernel_open_file_vfs_borrow(file);
            enum kernel_open_file_kind kind=kernel_open_file_kind(file);
            int packet_mapping=kind==KERNEL_OPEN_FILE_KIND_SOCKET &&
                kernel_socket_family(kernel_open_file_socket(file))==KERNEL_SOCKET_AF_PACKET;
            int secret_mapping = kind == KERNEL_OPEN_FILE_KIND_SECRETMEM;
            int uring_mapping = kind == KERNEL_OPEN_FILE_KIND_IO_URING;
            int object_mapping = kind == KERNEL_OPEN_FILE_KIND_BPF || packet_mapping ||
                secret_mapping || uring_mapping;
            if ((protections & LINUX_PROT_READ) &&
                (caller->personality & KERNEL_PERSONALITY_READ_IMPLIES_EXEC) &&
                !packet_mapping && !(source->mount && source->mount->noexec))
                protections |= LINUX_PROT_EXEC;
            /* mmap检查打开模式；epoll等对象没有read操作并不表示OFD无读权限。 */
            uint32_t access_mode=kernel_open_file_flags(file)&3U;
            int error=0;
            if ((flags&LINUX_MAP_HUGETLB) && !huge_file)
                error=-KERNEL_EINVAL;
            else if ((access_mode!=0U && access_mode!=2U) ||
                ((flags & LINUX_MAP_TYPE_MASK)==LINUX_MAP_SHARED &&
                 (protections & LINUX_PROT_WRITE) && access_mode!=1U && access_mode!=2U))
                error=-KERNEL_EACCES;
            else if ((protections & LINUX_PROT_EXEC) && source->mount && source->mount->noexec)
                error=-KERNEL_EPERM;
            else if (object_mapping) {
                if (!(mm_flags & KERNEL_MM_MAP_SHARED)) error=-KERNEL_EINVAL;
                else if (!secret_mapping && (protections & LINUX_PROT_EXEC)) error=-KERNEL_EPERM;
            } else if (kind!=KERNEL_OPEN_FILE_KIND_REGULAR && kind!=KERNEL_OPEN_FILE_KIND_ZERO)
                error=-KERNEL_ENODEV;
            if (error) {
                if (kernel_open_file_release(&file)!=KERNEL_OPEN_FILE_STATUS_OK)
                    return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
                decoded->value=error;
                return KERNEL_SYSCALL_STATUS_OK;
            }
            /* file mmap's backend setup records access, before population.
             * A later PTE refault does not create another file access. */
            if (kind==KERNEL_OPEN_FILE_KIND_REGULAR)
                kernel_vfs_file_accessed((struct kernel_vfs_file *)source,kernel_open_file_flags(file));
            struct kernel_open_file_description *perf_file=NULL;
            if (__builtin_expect(kernel_bpf_events_active(
                    (protections & LINUX_PROT_EXEC)?KERNEL_PERF_MMAP_EXEC:KERNEL_PERF_MMAP_DATA),0)) {
                if (kernel_open_file_acquire(file)) __builtin_trap();
                perf_file=file;
            }
            if (kind==KERNEL_OPEN_FILE_KIND_ZERO) {
                if ((mm_flags&KERNEL_MM_MAP_SHARED) && access_mode==0U)
                    mm_flags|=KERNEL_MM_MAP_NO_MAYWRITE;
                if (source->mount && source->mount->noexec)
                    mm_flags|=KERNEL_MM_MAP_NO_MAYEXEC;
                status=kernel_mm_mmap_anonymous(mm,request->arguments[0],mapped_length,
                    mm_permissions_from_linux(protections),mm_flags,&mapped_address);
            } else if (huge_file) {
                status=kernel_mm_mmap_hugetlb_file(mm,file,request->arguments[0],mapped_length,
                    request->arguments[5],mm_permissions_from_linux(protections),mm_flags,
                    !!(flags&LINUX_MAP_NORESERVE),&mapped_address);
                if (!status) mapped_length=(mapped_length+ARCH_MMU_HUGE_SIZE-1)&~(ARCH_MMU_HUGE_SIZE-1);
            } else if (object_mapping) {
                KERNEL_LOCK_SCOPE(mapping);
                uint64_t length=(request->arguments[1]+BOAROS_PAGE_MASK)&~BOAROS_PAGE_MASK;
                struct kernel_mm_mapped_object object={0};
                if (secret_mapping) {
                    object.acquire_page = kernel_secretmem_acquire_page;
                    object.may_write = 1;
                    object.secret = 1;
                } else if (uring_mapping) {
                    object.acquire_page = kernel_io_uring_mmap_page;
                    object.may_write = 1;
                    error = kernel_io_uring_mmap_begin(file, request->arguments[5], length);
                } else if (kind==KERNEL_OPEN_FILE_KIND_BPF) {
                    object.acquire_page=kernel_bpf_mmap_page;
                    object.may_write=!!(protections & LINUX_PROT_WRITE);
                    error=kernel_bpf_mmap_begin(file,request->arguments[5],length,
                        object.may_write,&mapping,&object.mapping_bytes);
                } else {
                    object.acquire_page=packet_mmap_page;
                    object.may_write=1;
                    error=kernel_socket_packet_ring_mmap_begin(kernel_open_file_socket(file),
                        request->arguments[5],length,&mapping,&object.mapping_bytes);
                }
                if (error) {
                    if (perf_file) (void)kernel_open_file_release(&perf_file);
                    if (kernel_open_file_release(&file)) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
                    decoded->value=error; return KERNEL_SYSCALL_STATUS_OK;
                }
                status=kernel_mm_mmap_object_shared(mm,file,request->arguments[0],
                    request->arguments[1],request->arguments[5],mm_permissions_from_linux(protections),
                    mm_flags,&object,&mapped_address);
            } else {
                error=kernel_open_file_mapping_backing(&file);
                if (error) {
                    if (perf_file) (void)kernel_open_file_release(&perf_file);
                    if (kernel_open_file_release(&file)) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
                    decoded->value=error;
                    return KERNEL_SYSCALL_STATUS_OK;
                }
                status = kernel_mm_mmap_file_private(
                mm,
                &file,
                request->arguments[0],
                request->arguments[1],
                request->arguments[5],
                mm_permissions_from_linux(protections),
                mm_flags,
                    &mapped_address);
            }
            if (perf_file) {
                if (!status) kernel_perf_mmap_event(caller,mapped_address,
                    (mapped_length+BOAROS_PAGE_MASK)&~BOAROS_PAGE_MASK,request->arguments[5],
                    mm_permissions_from_linux(protections),flags|(huge_file?LINUX_MAP_HUGETLB:0),
                    perf_file);
                (void)kernel_open_file_release(&perf_file);
            }
            if (file &&
                kernel_open_file_release(&file) !=
                    KERNEL_OPEN_FILE_STATUS_OK) {
                return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
            }
        }
    }
    if (status != KERNEL_MM_STATUS_OK &&
        status != KERNEL_MM_STATUS_INVALID_ARGUMENT &&
        status != KERNEL_MM_STATUS_NO_MEMORY &&
        status != KERNEL_MM_STATUS_CONFLICT &&
        status != KERNEL_MM_STATUS_LOCK_LIMIT && status != KERNEL_MM_STATUS_LOCK_PERMISSION &&
        status != KERNEL_MM_STATUS_ACCESS && status != KERNEL_MM_STATUS_SEALED) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    /* Linux commits mmap before best-effort population; a failed fault
     * leaves the mapping and any completed resident prefix intact. */
    if (!status && prefault && !populated)
        (void)kernel_mm_populate(mm,mapped_address,mapped_address+
            ((mapped_length+BOAROS_PAGE_MASK)&~BOAROS_PAGE_MASK),0);
    decoded->value = status == KERNEL_MM_STATUS_OK
                         ? (int64_t)mapped_address
                         : mmap_error(status);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_munmap(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    enum kernel_mm_status status;

    if (kernel_task_mm_borrow_mutable(caller, &mm) !=
        KERNEL_TASK_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    status = kernel_mm_munmap(mm,
                              arch_mmu_untag_address(request->arguments[0]),
                              request->arguments[1]);
    if (status != KERNEL_MM_STATUS_OK &&
        status != KERNEL_MM_STATUS_INVALID_ARGUMENT &&
        status != KERNEL_MM_STATUS_NO_MEMORY) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = status == KERNEL_MM_STATUS_OK
                         ? 0
                         : mmap_error(status);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_mremap(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    uint64_t address;
    if (kernel_task_mm_borrow_mutable(caller, &mm) !=
        KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    int result = kernel_mm_mremap(mm, arch_mmu_untag_address(request->arguments[0]),
        request->arguments[1], request->arguments[2], request->arguments[3],
        request->arguments[4], &address);
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = result ? result : (int64_t)address;
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_mprotect(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    uint64_t protections = request->arguments[2];
    enum kernel_mm_status status;

    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    if (!valid_linux_user_protections(protections, LINUX_PROT_GROWSDOWN)) {
        decoded->value = -KERNEL_EINVAL;
        return KERNEL_SYSCALL_STATUS_OK;
    }
    if (kernel_task_mm_borrow_mutable(caller, &mm) !=
        KERNEL_TASK_STATUS_OK) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    status = ((protections & LINUX_PROT_GROWSDOWN) ?
        kernel_mm_mprotect_growdown : kernel_mm_mprotect_personality)(mm,
                                arch_mmu_untag_address(request->arguments[0]),
                                request->arguments[1],
                                mm_permissions_from_linux(protections),
                                !!(caller->personality & KERNEL_PERSONALITY_READ_IMPLIES_EXEC));
    if (status != KERNEL_MM_STATUS_OK &&
        status != KERNEL_MM_STATUS_INVALID_ARGUMENT &&
        status != KERNEL_MM_STATUS_NOT_MAPPED &&
        status != KERNEL_MM_STATUS_NO_MEMORY &&
        status != KERNEL_MM_STATUS_ACCESS) {
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    if (status == KERNEL_MM_STATUS_ACCESS) {
        decoded->value = -KERNEL_EACCES;
    } else if (status == KERNEL_MM_STATUS_NOT_MAPPED ||
        status == KERNEL_MM_STATUS_NO_MEMORY) {
        decoded->value = -KERNEL_ENOMEM;
    } else {
        decoded->value = status == KERNEL_MM_STATUS_OK
                             ? 0
                             : -KERNEL_EINVAL;
    }
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_msync(
    struct kernel_task *caller,
    const struct kernel_syscall_request *request,
    struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    if (kernel_task_mm_borrow_mutable(caller, &mm) !=
        KERNEL_TASK_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = kernel_mm_msync(mm, arch_mmu_untag_address(request->arguments[0]),
        request->arguments[1], (uint32_t)request->arguments[2]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_madvise(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = kernel_mm_madvise(mm, arch_mmu_untag_address(request->arguments[0]), request->arguments[1],
        (int32_t)request->arguments[2]);
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_mlock(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK)
        return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    uint64_t address = request->arguments[0], length = request->arguments[1];
    switch (request->number) {
    case 228: decoded->value = kernel_mm_mlock(mm, arch_mmu_untag_address(address), length, 0); break;
    case 284: decoded->value = kernel_mm_mlock(mm, arch_mmu_untag_address(address), length, (uint32_t)request->arguments[2]); break;
    case 229: decoded->value = kernel_mm_munlock(mm, arch_mmu_untag_address(address), length); break;
    case 230: decoded->value = kernel_mm_mlockall(mm, (uint32_t)address); break;
    case 231: decoded->value = kernel_mm_munlockall(mm); break;
    default: return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    }
    return KERNEL_SYSCALL_STATUS_OK;
}

enum kernel_syscall_status syscall_handle_mincore(struct kernel_task *caller,
    const struct kernel_syscall_request *request, struct kernel_syscall_result *decoded)
{
    struct kernel_mm *mm;
    uint64_t address = arch_mmu_untag_address(request->arguments[0]);
    uint64_t length = request->arguments[1], destination = request->arguments[2];
    decoded->action = KERNEL_SYSCALL_ACTION_RETURN;
    decoded->value = -KERNEL_EINVAL;
    if (address & BOAROS_PAGE_MASK) return KERNEL_SYSCALL_STATUS_OK;
    decoded->value = -KERNEL_ENOMEM;
    if (kernel_user_range_check(address, length) || length > UINT64_MAX - BOAROS_PAGE_MASK) return KERNEL_SYSCALL_STATUS_OK;
    uint64_t pages = (length + BOAROS_PAGE_MASK) >> BOAROS_PAGE_SHIFT;
    decoded->value = -KERNEL_EFAULT;
    if (kernel_user_range_check(destination, pages)) return KERNEL_SYSCALL_STATUS_OK;
    if (kernel_task_mm_borrow_mutable(caller, &mm) != KERNEL_TASK_STATUS_OK) return KERNEL_SYSCALL_STATUS_INVALID_ARGUMENT;
    unsigned char residency[16];
    decoded->value = 0;
    while (pages) {
        unsigned batch = pages > sizeof(residency) ? sizeof(residency) : (unsigned)pages, completed = 0;
        int error = kernel_mm_mincore(mm, address, batch, residency, &completed);
        size_t copied = 0;
        if (completed && kernel_copy_to_user(mm, destination, residency, completed, &copied)) error = -KERNEL_EFAULT;
        if (error) { decoded->value = error; break; }
        address += (uint64_t)batch * BOAROS_PAGE_SIZE; destination += batch; pages -= batch;
    }
    return KERNEL_SYSCALL_STATUS_OK;
}
