#!/musl/busybox sh
case "${0##*/}" in
    ip)
        # BusyBox ip 忽略 veth 对端名称。携带两个名称提交路由 Netlink 请求。
        case "$#:$1:$2:$3:$5:$6:$7:$8" in
            '9:link:add:name:type:veth:peer:name') exec /boaros-tools/case -v "$4" "$9" ;;
        esac
        exec /musl/busybox ip "$@"
        ;;
    sysctl)
        if [ "$1" = -b ] && [ "$#" -gt 1 ]; then
            shift
            for key; do
                value=$(/musl/busybox sysctl -n "$key") || exit $?
                printf '%s' "$value"
            done
            exit 0
        fi
        exec /musl/busybox sysctl "$@"
        ;;
esac
exit 2
