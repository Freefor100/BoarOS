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
    # 100 轮接口切换，每轮四组回显请求，每组持续约 5 秒。
    case "$name:$limit" in
        if-mtu-change.sh:180) limit=2700 ;;
    esac
    set -- "$limit" "$shell" "$file"
    case "$name" in
        ar01.sh|nm01.sh) case_path=/boaros-tools/archive-support:/boaros-tools:$case_path ;;
        file01.sh|add_key05|df01.sh) case_path=/boaros-tools:$case_path ;;
        sendfile01.sh) case_path=/boaros-tools:$case_path ;;
    esac
    # LoongArch 的 hush 无法在 LTP 计时函数中按名称读取上层局部变量。
    case "${BOAROS_EVAL_ARCH:-}:$name" in
        loongarch:*.sh)
            case "$name" in
            ar01.sh|arping01.sh|cgroup_fj_function.sh|cgroup_fj_stress.sh|\
            cgroup_regression_test.sh|cpuacct.sh|cpuset_regression_test.sh|dccp_ipsec.sh|\
            dccp_ipsec_vti.sh|df01.sh|eject-tests.sh|evm_overlay.sh|file01.sh|fou01.sh|\
            fs_bind07-2.sh|fs_bind0[1-9].sh|fs_bind1[0-9].sh|fs_bind2[0-4].sh|\
            fs_bind_cloneNS0[1-7].sh|fs_bind_move0[1-9].sh|fs_bind_move1[0-9].sh|\
            fs_bind_move2[0-2].sh|fs_bind_rbind07-2.sh|fs_bind_rbind0[1-9].sh|\
            fs_bind_rbind[1-3][0-9].sh|fs_bind_regression.sh|gre0[12].sh|icmp-uni-basic.sh|\
            icmp-uni-vti.sh|if-addr-adddel.sh|if-addr-addlarge.sh|if-mtu-change.sh|if-route-adddel.sh|\
            if-route-addlarge.sh|if-updown.sh|if4-addr-change.sh|ima_keys.sh|\
            ima_measurements.sh|ima_policy.sh|ima_selinux.sh|ima_tpm.sh|ima_violations.sh|\
            iptables01.sh|ipvlan01.sh|lsmod01.sh|macvlan01.sh|macvtap01.sh|\
            mcast-group-multiple-socket.sh|mcast-group-same-group.sh|\
            mcast-group-single-socket.sh|mcast-group-source-filter.sh|mcast-pktfld01.sh|\
            mcast-queryfld0[1-6].sh|memcg_control_test.sh|memcg_failcnt.sh|\
            memcg_force_empty.sh|memcg_limit_in_bytes.sh|memcg_max_usage_in_bytes_test.sh|\
            memcg_memsw_limit_in_bytes_test.sh|memcg_move_charge_at_immigrate_test.sh|\
            memcg_regression_test.sh|memcg_stat_rss.sh|memcg_stat_test.sh|memcg_stress_test.sh|\
            memcg_subgroup_charge.sh|memcg_usage_in_bytes_test.sh|memcg_use_hierarchy_test.sh|\
            netns_breakns.sh|netns_comm.sh|nm01.sh|pids.sh|route-change-dst.sh|\
            route-change-gw.sh|route-change-if.sh|route-change-netlink-dst.sh|\
            route-change-netlink-gw.sh|route-change-netlink-if.sh|route-redirect.sh|\
            sctp_ipsec.sh|sctp_ipsec_vti.sh|sendfile01.sh|sit01.sh|sysctl02.sh|tcp_ipsec.sh|\
            tcp_ipsec_vti.sh|udp_ipsec.sh|udp_ipsec_vti.sh|unshare01.sh|vlan0[1-3].sh|\
            vxlan0[1-4].sh)
                set -- -i "$limit" /boaros-tools/dash "$file" ;;
            esac ;;
    esac
    case "$name" in
        mcast-*.sh|route-redirect.sh) set -- -r "$@" ;;
    esac
    PATH="$case_path" LD_LIBRARY_PATH="$case_library" "$runner" "$@"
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
skip=$(awk -F '\t' -v arch="${BOAROS_EVAL_ARCH:-}" -v "name=${5##*/}" -v libc="$libc" '
substr($0,1,length(name)+1) == (name FS) && $1 !~ /^#/ && ($4 == "" || $4 == libc) && ($5 == "" || $5 == arch) {
    printf "reason=%s source=%s", $3, $2
    exit
}' "$2") || exit 125
if [ -n "$skip" ]; then
    echo "BOAROS-CASE SKIP command=$5 $skip" >&2
    exit 125
fi
boaros_ltp_run "$1" "$3" "$4" "$5"
