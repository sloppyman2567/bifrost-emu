#!/usr/bin/env bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
task_tmp=$(mktemp -d /tmp/bifrost-multi-latch.XXXXXX)
trap 'rm -rf -- "$task_tmp"' EXIT
source Scripts/Testing/host_library.sh
build_host_library "$task_tmp/build.log"
"${CXX:-g++}" -O2 -std=c++20 -pthread -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source Tests/Unit/jit_multi_latch.cpp \
    "$HOST_LIB_DIR"/libbifrost.a $(sed -n "s/^LDFLAGS=//p" "$HOST_LIB_DIR"/.build-config) -o "$task_tmp/test"
for layout in default ordinary; do
    args=()
    [[ "$layout" == ordinary ]] && args+=(BIFROST_NO_CHAIN_SKIP=1)
    env -u BIFROST_ROOT -u BIFROST_NO_CHAIN -u BIFROST_CHAIN_SKIP -u BIFROST_NO_CHAIN_SKIP \
        "${args[@]}" timeout -s KILL 30 "$task_tmp/test"
done
