#!/bin/sh

boaros_ltp_excluded()
{
    local file=$1 name=${1##*/} exclusions=${BOAROS_DIAGNOSTIC_EXCLUDE:-} excluded
    while [ -n "$exclusions" ]; do
        case "$exclusions" in
            *' '*) excluded=${exclusions%% *}; exclusions=${exclusions#* } ;;
            *) excluded=$exclusions; exclusions= ;;
        esac
        if [ "$name" = "$excluded" ]; then
            echo "BOAROS-CASE EXCLUDE command=$file reason=user-requested-diagnostic-exclusion" >&2
            return 0
        fi
    done
    return 1
}

boaros_ltp_report_skip()
{
    echo "BOAROS-CASE SKIP command=$1 reason=$3 source=$2" >&2
}

boaros_ltp_run()
{
    local runner=$1 limit=$2 shell=$3 file=$4 name=${4##*/}
    local case_path=$PATH case_library=${LD_LIBRARY_PATH:-}
    if [ "$shell" = /glibc/busybox ]; then
        case_library="${LD_LIBRARY_PATH:-/glibc/lib}:/boaros-tools"
    fi
    set -- "$limit" "$shell" "$file"
    case "$name" in
        ar01.sh|nm01.sh) case_path=/boaros-tools/archive-support:/boaros-tools:$case_path ;;
        file01.sh|add_key05|df01.sh) case_path=/boaros-tools:$case_path ;;
        sendfile01.sh) case_path=/boaros-tools:$case_path ;;
    esac
    case "${BOAROS_EVAL_ARCH:-}:$name" in
        loongarch:ar01.sh|loongarch:nm01.sh|loongarch:file01.sh|\
        loongarch:df01.sh|loongarch:arping01.sh|loongarch:route-redirect.sh|loongarch:sendfile01.sh|\
        loongarch:if-route-addlarge.sh|loongarch:if-updown.sh|\
        loongarch:mcast-group-multiple-socket.sh|loongarch:mcast-group-same-group.sh)
            # Dash 适用于通过变量名读取调用者局部变量的 LTP 计时函数。
            set -- -i "$limit" /boaros-tools/dash "$file"
            ;;
    esac
    case "$name" in
        mcast-*.sh|route-redirect.sh) set -- -r "$@" ;;
    esac
    if [ "$name" = keyctl02 ] && [ -z "${KCONFIG_PATH:-}" ]; then
        local kconfig="${TMPDIR:-/tmp}/boaros-keyctl02-kconfig"
        printf '%s\n' '# CONFIG_PREEMPT_RT is not set' \
            '# CONFIG_PREEMPT_RT_FULL is not set' >"$kconfig" || return 125
        PATH="$case_path" LD_LIBRARY_PATH="$case_library" KCONFIG_PATH="$kconfig" "$runner" "$@"
    else
        PATH="$case_path" LD_LIBRARY_PATH="$case_library" "$runner" "$@"
    fi
}

# Standalone case command
[ "$#" = 5 ] || exit 125
[ -r "$2" ] || exit 125
if boaros_ltp_excluded "$5"; then exit 125; fi
# 正式流程在生成测例脚本时编译跳过表。独立执行单项可直接传入表文件。
case "$4" in
    */glibc/busybox) libc=glibc ;;
    */musl/busybox) libc=musl ;;
    *) libc= ;;
esac
skip=$(awk -F '\t' -v "name=${5##*/}" -v libc="$libc" '
substr($0,1,length(name)+1) == (name FS) && $1 !~ /^#/ && ($4 == "" || $4 == libc) {
    printf "reason=%s source=%s", $3, $2
    exit
}' "$2") || exit 125
if [ -n "$skip" ]; then
    echo "BOAROS-CASE SKIP command=$5 $skip" >&2
    exit 125
fi
boaros_ltp_run "$1" "$3" "$4" "$5"
