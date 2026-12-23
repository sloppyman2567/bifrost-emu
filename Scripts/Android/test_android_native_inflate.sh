#!/usr/bin/env bash
# Android's libz.so with the host-native inflate() (Source/System/Core/Inflate/NativeInflate.hpp). The fixture maps the library
# itself and prints a hash of everything its callers can see. The hashes are the same with the native path on, with it off and in
# the interpreter, and the path runs only where it should. Needs the musl cross compiler (make setup-tests) and a libz.so of the
# system image (Scripts/Android/android_provisioning.py), or BIFROST_LIBZ=FILE. SEEDS="1 2 3" picks other random streams.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
emu=${BIFROST_EMU:-$repo/bifrost-emu}
libz=${BIFROST_LIBZ:-$repo/build/android-framework/rootfs/system/lib64/libz.so}
[[ -f "$libz" ]] || { echo "FAIL: no libz.so at $libz"; exit 1; }
logs=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-android-native-inflate.XXXXXX")
trap 'rm -rf -- "$logs"' EXIT
Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc -O2 -Wall -Wextra -static Tests/Unit/android_native_inflate.c -o "$logs/fixture"
cp -L "$libz" "$logs/libz.so"

# run NAME SEED ROUNDS [ENV...] -- [EMULATOR ARGS...]
run() {
    local name=$1 seed=$2 rounds=$3; shift 3
    local -a env_args=()
    while [[ "$1" != -- ]]; do env_args+=("$1"); shift; done
    shift
    env -u BIFROST_ROOT "${env_args[@]}" timeout -s KILL 300 "$emu" --verbose "$@" "$logs/fixture" "$logs/libz.so" "$seed" "$rounds" \
        > "$logs/$name.out" 2> "$logs/$name.err" || { echo "FAIL: $name, seed $seed"; tail -5 "$logs/$name.out" "$logs/$name.err"; exit 1; }
}
native_calls() { sed -n 's/.*native inflate: \([0-9]*\) calls.*/\1/p' "$logs/$1.err" | tail -1; }

for seed in ${SEEDS:-1 2}; do
    run jit "$seed" 280 --
    run jit-off "$seed" 280 BIFROST_NO_NATIVE_LIBC=1 --
    calls=$(native_calls jit)
    ((${calls:-0} > 100000)) || { echo "FAIL: the native path ran ${calls:-0} times"; exit 1; }
    [[ -z "$(native_calls jit-off)" ]] || { echo "FAIL: the native path ran where it must not"; exit 1; }
    cmp "$logs/jit.out" "$logs/jit-off.out" || { echo "FAIL: seed $seed differs"; exit 1; }
    echo "seed $seed: the same with the native path on ($calls native calls) and off"
done
if [[ -z "${SKIP_INTERPRETER:-}" ]]; then
    run jit "$seed" 28 --
    run interpreter "$seed" 28 -- --no-jit  # much slower
    [[ -z "$(native_calls interpreter)" ]] || { echo "FAIL: the native path ran in the interpreter"; exit 1; }
    cmp "$logs/jit.out" "$logs/interpreter.out" || { echo "FAIL: the interpreter differs"; exit 1; }
    echo "seed $seed: the same in the interpreter"
fi
echo "android_native_inflate: ALL PASS"
