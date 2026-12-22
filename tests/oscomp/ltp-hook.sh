#!/bin/sh
set -e
if [ "$#" -ne 5 ]; then exit 125; fi
case "$5" in glibc|musl) ;; *) exit 125 ;; esac
count=$(grep -c '^[[:space:]]*"\$file"[[:space:]]*$' "$1" || :)
if [ "$count" != 1 ]; then
    echo 'BOAROS-EVAL LTP script shape changed; refusing to replace the flow' >&2
    exit 125
fi
{
    sed -n '1p' "$1"
    sed '1d; /^# Standalone case command$/,$d' "$3"
    cat <<'DISPATCH'
boaros_ltp_dispatch()
{
    if [ -n "${BOAROS_DIAGNOSTIC_EXCLUDE:-}" ] && boaros_ltp_excluded "$1"; then
        return 125
    fi
    case "${1##*/}" in
DISPATCH
    awk -F '\t' -v arch="${BOAROS_EVAL_ARCH:-}" -v libc="$5" '
        function quote(value) {
            gsub(/\047/, "\047\\\\\047\047", value)
            return "\047" value "\047"
        }
        NF && $1 !~ /^#/ && ($4 == "" || $4 == libc) && ($5 == "" || $5 == arch) {
            printf "        %s) boaros_ltp_report_skip \"$1\" %s %s; return 125 ;;\n",
                quote($1), quote($2), quote($3)
        }
    ' "$4"
    cat <<'DISPATCH'
    esac
    boaros_ltp_run /tmp/boaros-case "$BOAROS_LTP_CASE_TIMEOUT" "$BOAROS_CASE_SHELL" "$1"
}
DISPATCH
    sed -e '1d' \
        -e 's@^[[:space:]]*"\$file"[[:space:]]*$@    boaros_ltp_dispatch "$file"@' \
        -e 's@$(basename "\$file")@${file##*/}@g' "$1"
} >"$2"
