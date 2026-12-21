#!/bin/sh
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
cd "$root"
build_dir=${TMPFILE_HOST_BUILD:-build/host/tmpfile}
mkdir -p "$build_dir"
for shift in ${TMPFILE_HOST_SHIFTS:-12 14}; do
    ${HOST_CC:-cc} -std=gnu11 -O2 -g -Wall -Wextra -Werror -pthread \
        -ffunction-sections -fdata-sections -DBOAROS_PAGE_SHIFT="$shift" -DBOAROS_MAX_CPUS=2 \
        -Itests/host/mm -Itests/host/sync -idirafter include \
        tests/host/tmpfile_backend.c tests/host/mm/context.c kernel/cpu.c kernel/raw_lock.c kernel/credentials.c kernel/posix_acl.c fs/vfs.c \
        tests/host/sync/notifications.c kernel/sched/sync.c kernel/sched/park.c \
        kernel/physical_page.c mm/heap.c mm/memory_object.c mm/hugetlb.c \
        -Wl,--gc-sections,--wrap=kernel_heap_allocate_zeroed,--wrap=kernel_vfs_node_find,--wrap=kernel_vfs_node_lock,--wrap=kernel_vfs_publish_node,--wrap=kernel_vfs_nodes_idle \
        ${TMPFILE_HOST_FLAGS:-} -o "$build_dir/tmpfile-$shift"
    timeout 30s "$build_dir/tmpfile-$shift"
done
