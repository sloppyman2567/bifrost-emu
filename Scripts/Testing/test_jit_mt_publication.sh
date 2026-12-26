#!/usr/bin/env bash
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
task_tmp=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-mt-publication.XXXXXX")
trap 'rm -rf -- "$task_tmp"' EXIT
source Scripts/Testing/host_library.sh
build_host_library "$task_tmp/build.log"
"${CXX:-g++}" -O2 -std=c++20 -pthread -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source Tests/Unit/jit_mt_publication.cpp \
    "$HOST_LIB_DIR"/libbifrost.a $(sed -n "s/^LDFLAGS=//p" "$HOST_LIB_DIR"/.build-config) -o "$task_tmp/test"
for layout in default lean ordinary; do
    args=()
    [[ "$layout" == ordinary ]] && args+=(BIFROST_NO_CHAIN_SKIP=1)
    [[ "$layout" == lean ]] && args+=(BIFROST_QUICK_START=0)
    for large in 0 1; do
        env -u BIFROST_ROOT -u BIFROST_NO_CHAIN -u BIFROST_CHAIN_SKIP -u BIFROST_NO_CHAIN_SKIP \
            "${args[@]}" BIFROST_JIT_LARGE_RETIRE_RING="$large" timeout -s KILL 30 "$task_tmp/test"
    done
done
# Check actual storage on either side of the budget threshold, independently of the parser.
ring_size() {
    local mb=$1 slots=$2
    shift 2
    env -u BIFROST_ROOT -u BIFROST_JIT_LARGE_RETIRE_RING BIFROST_JIT_CACHE_MB="$mb" "$@" \
        timeout -s KILL 30 "$task_tmp/test" "$slots"
}
ring_size 127 4096
ring_size 128 16384
ring_size 127 16384 BIFROST_JIT_LARGE_RETIRE_RING=1
ring_size 128 4096 BIFROST_JIT_LARGE_RETIRE_RING=0
ring_size 127 4096 BIFROST_JIT_LARGE_RETIRE_RING=1junk
ring_size 128 16384 BIFROST_JIT_LARGE_RETIRE_RING=0junk
# Force deterministic old/new bank interleavings that guest code cannot schedule.
"${CXX:-g++}" -O2 -std=c++20 -pthread -fno-access-control -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source Tests/Unit/jit_cache_compaction.cpp \
    "$HOST_LIB_DIR"/libbifrost.a $(sed -n "s/^LDFLAGS=//p" "$HOST_LIB_DIR"/.build-config) -o "$task_tmp/compaction"
env -u BIFROST_ROOT -u BIFROST_NO_CHAIN -u BIFROST_NO_CHAIN_SKIP BIFROST_JIT_CACHE_MB=16 \
    timeout -s KILL 30 "$task_tmp/compaction"
# Pin a live generation while its worker retires the oldest batch with no spare chunks.
"${CXX:-g++}" -O2 -std=c++20 -pthread -fno-access-control -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source -Wl,--wrap=pthread_create Tests/Unit/jit_cache_worker.cpp \
    "$HOST_LIB_DIR"/libbifrost.a $(sed -n "s/^LDFLAGS=//p" "$HOST_LIB_DIR"/.build-config) -o "$task_tmp/worker"
for large in 0 1; do
    env -u BIFROST_ROOT -u BIFROST_NO_CHAIN -u BIFROST_NO_CHAIN_SKIP BIFROST_JIT_CACHE_MB=16 \
        BIFROST_JIT_LARGE_RETIRE_RING="$large" timeout -s KILL 30 "$task_tmp/worker" "$large"
done
