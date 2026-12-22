#!/bin/sh
# 发布盘上的 run-static.sh 和 run-dynamic.sh 缺少 shebang。
set -e
[ "$#" = 2 ] || exit 125
static=$(grep -c '^[[:space:]]*\./run-static\.sh[[:space:]]*$' "$1" || :)
dynamic=$(grep -c '^[[:space:]]*\./run-dynamic\.sh[[:space:]]*$' "$1" || :)
if [ "$static" != 1 ] || [ "$dynamic" != 1 ]; then
    echo 'BOAROS-EVAL libc-test script shape changed; refusing to replace the flow' >&2
    exit 125
fi
source_dir=$(dirname "$1")
for kind in static dynamic; do
    sed 's@^\./runtest\.exe -w \(entry-'"$kind"'\.exe clocale_mbfuncs\)[[:space:]]*$@./runtest.exe -t 30 -w \1@' \
        "$source_dir/run-$kind.sh" > "$2.$kind"
done
sed -e 's@^[[:space:]]*\./run-static\.sh[[:space:]]*$@"$BOAROS_CASE_SHELL" sh "$0.static"@' \
    -e 's@^[[:space:]]*\./run-dynamic\.sh[[:space:]]*$@"$BOAROS_CASE_SHELL" sh "$0.dynamic"@' "$1" > "$2"
