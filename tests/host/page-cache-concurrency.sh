#!/bin/sh
set -eu
case "${1:-all}" in all|parallel-writeback|metadata-pressure|same-disk-admission|writeback-wake|read-borrow-retire|snapshot-copy|small-files-sync|admission-credit|read-batch|allocation-claims|truncate|append-snapshot|detached-append|indexed-reclaim|pressure-domains|dirty-age|progress-owners|version-pool|pressure|pressure-errors|fallocate|durable-progress|datasync-times|durable-fixed-target|caller-metadata-owners|shared-mmap|mremap|fault-batch) ;; *) echo 'usage: page-cache-concurrency.sh [all|parallel-writeback|metadata-pressure|same-disk-admission|writeback-wake|read-borrow-retire|snapshot-copy|small-files-sync|admission-credit|read-batch|allocation-claims|truncate|append-snapshot|detached-append|indexed-reclaim|pressure-domains|dirty-age|progress-owners|version-pool|pressure|pressure-errors|fallocate|durable-progress|datasync-times|durable-fixed-target|caller-metadata-owners|shared-mmap|mremap]' >&2; exit 2;; esac
root=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
if [ "${1:-all}" = parallel-writeback ]; then
    CACHE_HOST_FLAGS="${CACHE_HOST_FLAGS:-} -DBOAROS_USER_SMP=1"
    CACHE_HOST_BUILD=${CACHE_HOST_BUILD:-build/host/cache-parallel-writeback}
fi
if [ "${1:-all}" = detached-append ]; then
    CACHE_HOST_FLAGS="${CACHE_HOST_FLAGS:-} -DCACHE_HOST_DETACHED_WRITEBACK"
    CACHE_HOST_LDFLAGS="${CACHE_HOST_LDFLAGS:-} -Wl,--wrap=jbd_journal_submit_data_plan"
    CACHE_HOST_SHIFTS=${CACHE_HOST_SHIFTS:-12}
    CACHE_HOST_BLOCKS=${CACHE_HOST_BLOCKS:-4096}
fi
build_dir=${CACHE_HOST_BUILD:-build/host/cache}
mkdir -p "$build_dir"
for shift in ${CACHE_HOST_SHIFTS:-12 14}; do
    ${HOST_CC:-cc} -std=gnu11 ${CACHE_HOST_OPT:--O2} -g -Wall -Wextra -Werror -pthread \
        -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT="$shift" -DBOAROS_MAX_CPUS=2 ${CACHE_HOST_FLAGS:-} \
        -DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_USE_USER_MALLOC=1 -DCONFIG_DEBUG_ASSERT=0 \
        -include tests/host/lwext4_memory.h \
        -Wno-unused-but-set-variable -Wno-stringop-truncation -Ithird_party/lwext4/include \
        -Itests/host/mm -Itests/host/sync -idirafter include \
        ${CACHE_HOST_TEST_SOURCE:-tests/host/page_cache_concurrency.c} tests/host/mm/context.c \
        tests/host/mm/disk_context.c tests/host/sync/notifications.c kernel/cpu.c kernel/raw_lock.c \
        kernel/credentials.c kernel/posix_acl.c kernel/sched/sync.c kernel/sched/accounting.c kernel/sched/park.c kernel/physical_page.c \
        mm/heap.c mm/memory_object.c mm/hugetlb.c fs/vfs.c fs/tmpfs.c fs/file_mapping.c \
        fs/record_lock.c fs/flock.c fs/page_cache.c fs/ext4_backend.c fs/lwext4_port.c \
        kernel/block.c third_party/lwext4/src/*.c ${CACHE_HOST_SOURCES:-} \
        -Wl,--wrap=memcpy,--gc-sections,--wrap=kernel_time_monotonic_ns,--wrap=kernel_vfs_node_pread,--wrap=kernel_vfs_node_pread_batch,--wrap=physical_page_allocate,--wrap=physical_page_allocate_batch,--wrap=kernel_heap_allocate_zeroed,--wrap=kernel_heap_allocate,--wrap=kernel_vfs_node_writeback,--wrap=ext4_fpwrite_batch,--wrap=ext4_fpwrite_files,--wrap=ext4_trans_write_data,--wrap=ext4_trans_write_data_batch,--wrap=ext4_balloc_verify_bitmap_csum,--wrap=kernel_thread_join,--wrap=kernel_open_file_prepare_mapping_page \
        -Wl,--wrap=kernel_raw_lock_acquire,--wrap=kernel_raw_rwlock_write_acquire,--wrap=kernel_rwlock_read,--wrap=kernel_rwlock_write,--wrap=kernel_rwlock_try_write,--wrap=kernel_wait_prepare,--wrap=kernel_wait_park,--wrap=kernel_wait_queue_destroy,--wrap=physical_page_acquire,--wrap=physical_page_release,--wrap=physical_page_available,--wrap=kernel_vfs_sync_complete \
        -Wl,--wrap=ext4_file_writeback_times,--wrap=ext4_file_sync_metadata_mode,--wrap=kernel_vfs_node_find,--wrap=ext4_mount_setup_inode_observer ${CACHE_HOST_LDFLAGS:-} \
        -Wl,--wrap=ext4_filesystem_sync_metadata,--wrap=ext4_fpwrite_mapped_try,--wrap=ext4_fpwrite_mapped_batch,--wrap=ext4_fpwrite_batch_wait,--wrap=kernel_heap_allocate_zeroed_batch_nosleep -o "$build_dir/concurrency-$shift"
    if [ "${1:-all}" = all ] || [ "${1:-all}" = writeback-wake ]; then
        timeout 15s "$build_dir/concurrency-$shift" - writeback-wake
        if [ "${1:-all}" = writeback-wake ]; then continue; fi
    fi
    for block in ${CACHE_HOST_BLOCKS:-1024 4096}; do
        if [ "${1:-all}" = all ]; then
            # Count only foreground fsync batches. Background cleanup from
            # the pressure tests must not satisfy the first-batch handshake.
            image="$build_dir/executor-$shift-$block.img"
            truncate -s 32M "$image"
            mkfs.ext4 -q -F -b "$block" "$image"
            timeout 20s "$build_dir/concurrency-$shift" "$image" executor-range
            e2fsck -fn "$image" > "$build_dir/fsck-executor-$shift-$block.log" 2>&1
            image="$build_dir/metadata-pressure-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            timeout 20s "$build_dir/concurrency-$shift" "$image" metadata-pressure
            e2fsck -fn "$image" > "$build_dir/fsck-metadata-pressure-$shift-$block.log" 2>&1
            image="$build_dir/read-borrow-retire-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            timeout 20s "$build_dir/concurrency-$shift" "$image" read-borrow-retire
            e2fsck -fn "$image" > "$build_dir/fsck-read-borrow-retire-$shift-$block.log" 2>&1
        fi
        if [ "${1:-all}" = indexed-reclaim ]; then
            image="$build_dir/indexed-reclaim-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            timeout 20s "$build_dir/concurrency-$shift" "$image" indexed-reclaim
            e2fsck -fn "$image" > "$build_dir/fsck-indexed-reclaim-$shift-$block.log" 2>&1
            continue
        fi
        if [ "${1:-all}" = parallel-writeback ] || [ "${1:-all}" = metadata-pressure ] || [ "${1:-all}" = read-borrow-retire ] || [ "${1:-all}" = snapshot-copy ] || [ "${1:-all}" = small-files-sync ] || [ "${1:-all}" = admission-credit ] || [ "${1:-all}" = same-disk-admission ] || [ "${1:-all}" = read-batch ] || [ "${1:-all}" = allocation-claims ] || [ "${1:-all}" = dirty-age ] || [ "${1:-all}" = progress-owners ] || [ "${1:-all}" = version-pool ] || [ "${1:-all}" = append-snapshot ] || [ "${1:-all}" = detached-append ]; then
            image="$build_dir/$1-$shift-$block.img"
            truncate -s 32M "$image"
            if [ "$1" = small-files-sync ]; then
                mkfs.ext4 -q -F -b "$block" -g 1024 "$image"
            else
                mkfs.ext4 -q -F -b "$block" "$image"
            fi
            timeout 20s "$build_dir/concurrency-$shift" "$image" "$1"
            e2fsck -fn "$image" > "$build_dir/fsck-$1-$shift-$block.log" 2>&1
            continue
        fi
        if [ "${1:-all}" = pressure-domains ]; then
            image="$build_dir/pressure-domains-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            cp "$image" "$image-other"
            timeout 20s "$build_dir/concurrency-$shift" "$image" pressure-domains
            e2fsck -fn "$image" > "$build_dir/fsck-domains-$shift-$block.log" 2>&1
            e2fsck -fn "$image-other" > "$build_dir/fsck-domains-other-$shift-$block.log" 2>&1
            fault="$build_dir/domain-start-failure-$shift-$block.img"
            truncate -s 32M "$fault"; mkfs.ext4 -q -F -b "$block" "$fault"
            timeout 20s "$build_dir/concurrency-$shift" "$fault" domain-start-failure
            continue
        fi
        if [ "${1:-all}" = mremap ] || [ "${1:-all}" = shared-mmap ] || [ "${1:-all}" = fault-batch ]; then
            image="$build_dir/$1-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            timeout 20s "$build_dir/concurrency-$shift" "$image" "$1"
            e2fsck -fn "$image" > "$build_dir/fsck-$1-$shift-$block.log" 2>&1
            continue
        fi
        if [ "${1:-all}" = caller-metadata-owners ] || [ "${1:-all}" = all ]; then
            image="$build_dir/caller-metadata-owners-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            timeout 15s "$build_dir/concurrency-$shift" "$image" caller-metadata-owners
            e2fsck -fn "$image" > "$build_dir/fsck-caller-metadata-owners-$shift-$block.log" 2>&1
            if [ "${1:-all}" = caller-metadata-owners ]; then continue; fi
        fi
        if [ "${1:-all}" = durable-progress ] || [ "${1:-all}" = datasync-times ] || [ "${1:-all}" = durable-fixed-target ]; then
            image="$build_dir/durable-progress-$shift-$block.img"
            truncate -s 32M "$image"; mkfs.ext4 -q -F -b "$block" "$image"
            timeout 15s "$build_dir/concurrency-$shift" "$image" "$1"
            e2fsck -fn "$image" > "$build_dir/fsck-durable-progress-$shift-$block.log" 2>&1
            continue
        fi
        if [ "${1:-all}" = fallocate ]; then
            for journal in ${FALLOCATE_HOST_JOURNALS:-journal nonjournal}; do
              for scenario in ${FALLOCATE_HOST_CASES:-${FALLOCATE_HOST_CASE:-fallocate}}; do
                image="$build_dir/$scenario-$shift-$block-$journal.img"
                truncate -s "${FALLOCATE_HOST_IMAGE_SIZE:-32M}" "$image"
                features=has_journal
                [ "$journal" = journal ] || features=^has_journal
                mkfs.ext4 -q -F -b "$block" -O "$features" "$image"
                timeout "${FALLOCATE_HOST_TIMEOUT:-30}s" "$build_dir/concurrency-$shift" "$image" "$scenario"
                e2fsck -fn "$image" > "$build_dir/fsck-$scenario-$shift-$block-$journal.log" 2>&1
                printf 'PASS %s page_shift=%s fs_block=%s %s; e2fsck clean\n' "$scenario" "$shift" "$block" "$journal"
              done
            done
            continue
        fi
        if [ "${1:-all}" = pressure ] || [ "${1:-all}" = pressure-errors ]; then
            scenarios='write-pressure-other-eio write-pressure-other-enospc'
            if [ "${1:-all}" = pressure ]; then scenarios="write-pressure write-pressure-full write-pressure-eio write-pressure-oom $scenarios"; fi
            for scenario in $scenarios; do
                image="$build_dir/$scenario-$shift-$block.img"
                truncate -s 32M "$image"
                mkfs.ext4 -q -F -b "$block" "$image"
                timeout 30s "$build_dir/concurrency-$shift" "$image" "$scenario"
                e2fsck -fn "$image" > "$build_dir/fsck-$scenario-$shift-$block.log" 2>&1
            done
            continue
        fi
        truncate -s 32M "$build_dir/truncate-$shift-$block.img"
        mkfs.ext4 -q -F -b "$block" "$build_dir/truncate-$shift-$block.img"
        timeout 15s "$build_dir/concurrency-$shift" "$build_dir/truncate-$shift-$block.img" truncate-writeback
        e2fsck -fn "$build_dir/truncate-$shift-$block.img" > "$build_dir/fsck-truncate-$shift-$block.log" 2>&1
        if [ "${1:-all}" = truncate ]; then continue; fi
        # Keep space for both actor groups' files and ext4 reservations
        # when each test page occupies sixteen 1 KiB blocks.
        truncate -s 64M "$build_dir/image-$shift-$block.img"
        mkfs.ext4 -q -F -b "$block" "$build_dir/image-$shift-$block.img"
        timeout "${CACHE_HOST_TIMEOUT:-120}s" "$build_dir/concurrency-$shift" "$build_dir/image-$shift-$block.img"
        e2fsck -fn "$build_dir/image-$shift-$block.img" > "$build_dir/fsck-$shift-$block.log" 2>&1
    done
done
