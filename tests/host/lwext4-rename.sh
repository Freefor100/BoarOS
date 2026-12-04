#!/bin/sh
set -eu
root=$(CDPATH='' cd -- "$(dirname -- "$0")/../.." && pwd)
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT HUP INT TERM
${HOST_CC:-cc} -std=gnu11 -O1 -g -Wall -Wextra -Werror \
    -Wno-unused-but-set-variable -Wno-stringop-truncation \
    -DBOAROS_MAX_CPUS=2 -DBOAROS_PAGE_SHIFT=${RENAME_TEST_PAGE_SHIFT:-12} \
    -DCONFIG_USE_DEFAULT_CFG=1 -DCONFIG_USE_USER_MALLOC=1 ${RENAME_TEST_CFLAGS:-} \
    -Wl,--wrap=ext4_fs_get_inode_ref_read,--wrap=ext4_fs_inode_ref_write \
    -Wl,--wrap=ext4_dir_find_entry,--wrap=ext4_dir_remove_entry,--wrap=ext4_crc32c \
    -include "$root/tests/host/lwext4_memory.h" \
    -I"$root/third_party/lwext4/include" -idirafter "$root/include" \
    "$root"/third_party/lwext4/src/*.c "$root/tests/host/lwext4_rename.c" \
    "$root/tests/host/block_fault.c" "$root/kernel/block.c" "$root/tests/host/block_runtime.c" "$root/kernel/raw_lock.c" "$root/tests/host/sync/notifications.c" -I"$root/tests/host/block_model" -pthread -o "$work/probe"
check_fs() {
    e2fsck -fn "$1" > "$work/fsck.log" 2>&1 || { cat "$work/fsck.log"; exit 1; }
}
if [ "${1:-all}" = nojournal ]; then
    for size in 1024 4096; do
        truncate -s 4M "$work/full.img"
        mkfs.ext4 -q -F -b "$size" -O ^has_journal "$work/full.img"
        timeout 30 "$work/probe" "$work/full.img" nojournal-full
        check_fs "$work/full.img"
    done
    exit 0
fi
if [ "${1:-all}" = ext2 ]; then
    for size in 1024 4096; do
        truncate -s 32M "$work/test.img"
        mkfs.ext2 -q -F -b "$size" "$work/test.img"
        timeout 30 "$work/probe" "$work/test.img" ext2-namespace
        check_fs "$work/test.img"
        for operation in ext2-io ext2-exchange-io; do
            cp "$work/test.img" "$work/io.img"
            writes=$(timeout 30 "$work/probe" "$work/io.img" "$operation" 0)
            [ "$writes" -gt 1 ]
            check_fs "$work/io.img"
            for write in 1 "$writes"; do
                cp "$work/test.img" "$work/io.img"
                timeout 30 "$work/probe" "$work/io.img" "$operation" "$write"
                timeout 30 "$work/probe" "$work/io.img" ext2-dirty
            done
        done
        truncate -s 2M "$work/full.img"
        mkfs.ext2 -q -F -b "$size" "$work/full.img"
        timeout 30 "$work/probe" "$work/full.img" ext2-full
        check_fs "$work/full.img"
        mkfs.ext4 -q -F -b "$size" "$work/test.img"
        timeout 30 "$work/probe" "$work/test.img" ext2-mount-reject
    done
    exit 0
fi
for size in 1024 4096; do
    for directory in dir_index '^dir_index'; do
        for orphan in orphan_file '^orphan_file'; do
            truncate -s 32M "$work/base.img"
            mkfs.ext4 -q -F -b "$size" -O "$directory,$orphan" "$work/base.img"
            timeout 30 "$work/probe" "$work/base.img" seed
            for mode in basic exchange serial-refs source-leaf-split hardlink wide readonly; do
                cp "$work/base.img" "$work/test.img"
                timeout 30 "$work/probe" "$work/test.img" "$mode"
                check_fs "$work/test.img"
            done
            for damage in parent entry leaf; do
                cp "$work/base.img" "$work/damaged.img"
                timeout 30 "$work/probe" "$work/damaged.img" damage "$damage"
                timeout 30 "$work/probe" "$work/damaged.img" reject "$damage"
            done
            truncate -s 32M "$work/split.img"
            mkfs.ext4 -q -F -b "$size" -O "$directory,$orphan" "$work/split.img"
            timeout 30 "$work/probe" "$work/split.img" seed-split
            for kind in same file dir insert split link link-split unlink-alias rename-alias last-unlink orphan-reclaim; do
                base="$work/base.img"
                [ "$kind" != split ] && [ "$kind" != link-split ] || base="$work/split.img"
                case "$kind" in
                    unlink-alias|rename-alias|last-unlink|orphan-reclaim)
                        cp "$base" "$work/links.img"
                        timeout 30 "$work/probe" "$work/links.img" seed-links "$kind"
                        base="$work/links.img"
                        ;;
                esac
                cp "$base" "$work/test.img"
                set -- $(timeout 30 "$work/probe" "$work/test.img" mutate "$kind")
                [ "$#" -eq 3 ]
                total=$1; writes=$2; flushes=$3
                [ "$total" -eq "$((writes + flushes))" ]
                [ "$total" -gt 0 ] && [ "$writes" -gt 0 ] && [ "$flushes" -gt 0 ]
                timeout 30 "$work/probe" "$work/test.img" verify "$kind"
                check_fs "$work/test.img"
                for fault in write flush; do
                    limit=$writes
                    [ "$fault" != flush ] || limit=$flushes
                    boundary=1
                    while [ "$boundary" -le "$limit" ]; do
                        cp "$base" "$work/test.img"
                        timeout 30 "$work/probe" "$work/test.img" "io-$fault" "$kind" "$boundary"
                        timeout 30 "$work/probe" "$work/test.img" verify "$kind"
                        timeout 30 "$work/probe" "$work/test.img" verify "$kind"
                        check_fs "$work/test.img"
                        boundary=$((boundary + 1))
                    done
                done
                for order in 0 1; do
                    event=1
                    while [ "$event" -le "$total" ]; do
                        cp "$base" "$work/test.img"
                        status=0
                        timeout 30 "$work/probe" "$work/test.img" mutate "$kind" "$event" "$order" > /dev/null || status=$?
                        [ "$status" -eq 75 ]
                        timeout 30 "$work/probe" "$work/test.img" verify "$kind"
                        timeout 30 "$work/probe" "$work/test.img" verify "$kind"
                        check_fs "$work/test.img"
                        event=$((event + 1))
                    done
                done
                cp "$base" "$work/test.img"
                allocations=$(timeout 30 "$work/probe" "$work/test.img" oom "$kind")
                allocation=1
                while [ "$allocation" -le "$allocations" ]; do
                    cp "$base" "$work/test.img"
                    timeout 30 "$work/probe" "$work/test.img" oom "$kind" "$allocation" > /dev/null
                    timeout 30 "$work/probe" "$work/test.img" verify "$kind"
                    check_fs "$work/test.img"
                    allocation=$((allocation + 1))
                done
                printf 'PASS: %s %s %s %s: %s power cuts x2, %s write failures, %s flush failures, %s allocation injections\n' "$size" "$directory" "$orphan" "$kind" "$total" "$writes" "$flushes" "$allocations"
            done
        done
    done
done
