#!/bin/sh
set -eu
export FILE_IO_HOST_TEST_SOURCE=tests/host/tcp_info.c
export FILE_IO_HOST_BUILD=${FILE_IO_HOST_BUILD:-build/host/tcp-info}
export FILE_IO_HOST_FLAGS="${FILE_IO_HOST_FLAGS:-} -include string.h"
exec sh "$(dirname "$0")/file-io-concurrency.sh"
