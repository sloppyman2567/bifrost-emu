#!/usr/bin/env bash
# Exercise MT promoted B loops, conditional controls, side exits, faults, and invalidation.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=${BIFROST_EMU:-$repo/bifrost-emu}
build=$(mktemp -d /tmp/bifrost-hot-region.XXXXXXXX)
trap 'rm -f "$build"/{direct,conditional,revoke}; rmdir "$build"' EXIT
cc=${CROSS_CC:-aarch64-linux-gnu-gcc}
for shape in direct conditional; do
    flags=()
    [[ $shape == conditional ]] && flags+=(-DCONTROL)
    "$cc" -static -pthread -O2 "${flags[@]}" "$repo/Tests/Unit/Carry/jit_hot_region_exit.c" -o "$build/$shape"
    timeout 20 qemu-aarch64 "$build/$shape"
    timeout 20 "$emu" --no-jit "$build/$shape"
    for setting in BIFROST_CARRY=0 BIFROST_CARRY_AFTER=0 BIFROST_CARRY_AFTER=2 BIFROST_CARRY_AFTER=2048; do
        env "$setting" timeout 20 "$emu" "$build/$shape"
        env "$setting" timeout 20 "$emu" "$build/$shape" mt
    done
done
"$cc" -static -pthread -O2 "$repo/Tests/Unit/Carry/jit_hot_region_revoke.c" -o "$build/revoke"
timeout 20 qemu-aarch64 "$build/revoke"
timeout 20 "$emu" --no-jit "$build/revoke"
BIFROST_CARRY_AFTER=2 timeout 20 "$emu" "$build/revoke"
echo 'jit_hot_region: ALL PASS'
