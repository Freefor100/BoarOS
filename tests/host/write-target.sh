#!/bin/sh
set -eu
FILE_IO_HOST_BUILD=${WRITE_TARGET_HOST_BUILD:-build/host/write-target} \
FILE_IO_HOST_TEST_SOURCE=tests/host/write_target.c FILE_IO_HOST_TCP=0 \
FILE_IO_HOST_FLAGS="${FILE_IO_HOST_FLAGS:-} -DWRITE_TARGET_JOURNAL_CLOCK=1" \
FILE_IO_HOST_LDFLAGS="${FILE_IO_HOST_LDFLAGS:-} -Wl,--wrap=kernel_vfs_node_pread_batch,--wrap=kernel_uaccess_pin_user_pair" \
sh "$(dirname -- "$0")/file-io-concurrency.sh"
