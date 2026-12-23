#!/musl/busybox sh
set -e
BB=/musl/busybox
$BB mkdir -p /bin /lib /lib64 /usr/lib64 /tmp /dev/misc /dev/block /dev/shm /proc /sys
$BB --install -s /bin
$BB ln -s /musl/busybox /bin/busybox
# BOAROS_LOADER_LINKS
$BB mknod -m 666 /dev/null c 1 3
$BB mknod -m 666 /dev/zero c 1 5
$BB mknod -m 600 /dev/console c 5 1
$BB mknod -m 600 /dev/ttyS0 c 4 64
$BB mknod -m 666 /dev/tty c 5 0
$BB mknod -m 666 /dev/random c 1 8
$BB mknod -m 666 /dev/urandom c 1 9
$BB mknod -m 600 /dev/rtc0 c 10 135
$BB ln -s /dev/rtc0 /dev/rtc
$BB ln -s /dev/rtc0 /dev/misc/rtc
$BB mknod -m 600 /dev/block/252:0 b 252 0
# BOAROS_LOCAL_DEVICE_NODES
exec </dev/console >/dev/console 2>&1
$BB mount -t proc proc /proc
$BB mount -t sysfs sysfs /sys
$BB mount -t tmpfs -o mode=1777 tmpfs /dev/shm
$BB chmod 1777 /tmp
# 发布镜像中的 run-all.sh 权限为 0644，直接执行需要补上执行位。
$BB chmod +x /glibc/basic/run-all.sh /musl/basic/run-all.sh
export HOME=/ TERM=vt100
# BOAROS_LOCAL_DISKS
# BOAROS_CASE_PAYLOAD
groups=${BOAROS_EVAL_GROUPS:-'basic busybox cyclictest iozone iperf libcbench libctest lmbench lua netperf ltp'}
export BOAROS_LTP_CASE_TIMEOUT=${BOAROS_LTP_CASE_TIMEOUT:-300}
case " $groups " in
    *' ltp '*)
        $BB ln -sf /boaros-tools/ltp-net-tools.sh /bin/ip
        $BB ln -sf /boaros-tools/ltp-net-tools.sh /bin/sysctl
        modules_dir=/lib/modules/$($BB uname -r)
        $BB mkdir -p "$modules_dir"
        : >> "$modules_dir/modules.dep"
        if ! $BB grep -Fxq 'kernel/drivers/net/veth.ko' "$modules_dir/modules.builtin" 2>/dev/null; then
            printf '%s\n' 'kernel/drivers/net/veth.ko' >> "$modules_dir/modules.builtin"
        fi
        # 权限测例通过 C 库从可写根盘查询 root 和 nobody。
        $BB mkdir -p /etc
        root_entry='root:x:0:0:root:/root:/bin/sh'
        nobody_entry='nobody:x:65534:65534:nobody:/:/bin/false'
        if [ ! -e /etc/passwd ]; then
            printf '%s\n' "$root_entry" "$nobody_entry" > /etc/passwd
        else
            if ! $BB grep -q '^root:' /etc/passwd; then
                printf '\n%s\n' "$root_entry" >> /etc/passwd
            fi
            if ! $BB grep -q '^nobody:' /etc/passwd; then
                printf '\n%s\n' "$nobody_entry" >> /etc/passwd
            fi
        fi
        if [ ! -e /etc/group ]; then
            printf '%s\n' 'root:x:0:' 'daemon:x:1:' 'nogroup:x:65534:' > /etc/group
        fi
        ;;
esac
for group in $groups; do
    if [ "$group" = ltp ]; then
        # 两组共用客机的控制组层级，由启动脚本持有挂载，测例管理自己的子组。
        $BB mkdir -p /tmp/cgroup_unified
        $BB mount -t cgroup2 cgroup2 /tmp/cgroup_unified
    fi
    for libc in glibc musl; do
        (
            cd /$libc
            export PATH=/bin:/$libc:/$libc/ltp/testcases/bin:.
            export LD_LIBRARY_PATH=/$libc/lib
            # LoongArch 的 musl 通过 linux-sched.so 使用内核调度接口。
            if [ "$libc" = musl ] && [ -n "${BOAROS_LINUX_SCHED_PRELOAD:-}" ]; then
                export LD_PRELOAD=$BOAROS_LINUX_SCHED_PRELOAD
            else
                unset LD_PRELOAD
            fi
            if [ "$group" = lmbench ]; then
                $BB mkdir -p /code/lmbench_src/bin/build
                $BB ln -sf /$libc/lmbench_all /code/lmbench_src/bin/build/lmbench_all
            fi
            echo "BOAROS-EVAL ENTER $group-$libc"
            set +e
            if [ "$group" = ltp ]; then
                export LTPROOT=/$libc/ltp
                export LTP_TIMEOUT_MUL=3
                # LTP 的 test.sh 必须先于 libc 根目录的同名 Lua 驱动脚本。
                export PATH=/bin:$LTPROOT/testcases/bin:/$libc:.
                export BOAROS_CASE_SHELL=/$libc/busybox
                if ! $BB sh /tmp/boaros-ltp-hook.sh ./ltp_testcode.sh /tmp/boaros-ltp-$libc.sh \
                        /tmp/boaros-ltp-case.sh /tmp/boaros-ltp-skips.tsv "$libc"; then
                    result=125
                else
                    /$libc/busybox sh /tmp/boaros-ltp-$libc.sh
                    result=$?
                fi
            elif [ "$group" = libctest ]; then
                export BOAROS_CASE_SHELL=/$libc/busybox
                if ! $BB sh /tmp/boaros-libctest-hook.sh ./libctest_testcode.sh /tmp/boaros-libctest-$libc.sh; then
                    result=125
                else
                    /$libc/busybox sh /tmp/boaros-libctest-$libc.sh
                    result=$?
                fi
            elif [ "$group" = iozone ]; then
                # RR 时间片是系统参数，本组结束时恢复原值。
                rr_path=/proc/sys/kernel/sched_rr_timeslice_ms
                old_rr_ms=$($BB cat "$rr_path") || exit 125
                trap 'printf "%s\n" "$old_rr_ms" > "$rr_path" || exit 125' EXIT
                printf '50\n' > "$rr_path" || exit 125
                /glibc/busybox chrt -r 1 /$libc/busybox sh ./iozone_testcode.sh
                result=$?
                printf '%s\n' "$old_rr_ms" > "$rr_path" || exit 125
                trap - EXIT
            elif [ "$group" = lmbench ]; then
                export ENOUGH=10000
                lmbench_script=/tmp/boaros-lmbench-$libc.sh
                # lat_fs 从固定参数槽读取目录，lmdd 按固定字节数运行。
                if $BB sed -E \
                    's@^(\./lmbench_all[[:blank:]]+(lat_(syscall|select|sig|pipe|proc|pagefault|mmap|ctx)|bw_(pipe|file_rd|mmap_rd)))([[:blank:]]|$)@\1 -N 3\5@' \
                    ./lmbench_testcode.sh > "$lmbench_script"; then
                    /$libc/busybox sh "$lmbench_script"
                    result=$?
                else
                    result=125
                fi
            else
                /$libc/busybox sh ./${group}_testcode.sh
                result=$?
            fi
            echo "BOAROS-EVAL EXIT $group-$libc status=$result"
        )
    done
    if [ "$group" = ltp ]; then
        $BB umount /tmp/cgroup_unified
    fi
done
echo 'BOAROS-EVAL COMPLETE'
