#!/usr/bin/env bash
# Bionic's pthread mutexes under linker64: FrostJIT does the call on a free mutex itself
# (External/frostjit/Source/FrostJIT/CodeGen/Native/NativeMutex.cpp) in the builds of Bionic it knows. The fixture gives the same results with
# that on, off and in the interpreter, for each Bionic here: the fetched runtime's, the system image's and the one with the fast time
# conversion. A Bionic nobody has read yet fails the test. Needs clang, lld and the pinned runtime. BENCH=1 prints speeds as well.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
emu=${BIFROST_EMU:-$repo/bifrost-emu}
runtime=${BIFROST_ANDROID_ROOT:-$repo/Tools/android-runtime/rootfs}
image=$repo/build/android-framework/rootfs
work=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-android-native-mutex.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
python3 Tools/Android/fetch-android-runtime.py --destination "$runtime" > /dev/null
bionic=apex/com.android.runtime/lib64/bionic

# root NAME FROM [LIBC]: a small guest root with linker64 and Bionic from FROM, and the fixture linked against them
root() {
    local to=$work/$1 from=$2
    mkdir -p "$to/system/bin" "$to/$bionic" "$to/data/local/tmp" "$to/dev" "$to/proc"
    cp -L "$from/system/bin/linker64" "$to/system/bin/linker64"
    cp -L "$from/$bionic/"lib{c,dl,m}.so "$to/$bionic/"
    [[ -z "${3:-}" ]] || cp -L "$3" "$to/$bionic/libc.so"
    clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -ffreestanding -fno-builtin -fPIE -pie -O2 -mno-outline-atomics \
        -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 -Wl,-rpath,"/$bionic" -Wl,--allow-shlib-undefined \
        Tests/Unit/android_bionic_start.S Tests/Unit/android_bionic_mutex.c "$to/$bionic/libc.so" "$to/$bionic/libdl.so" \
        -o "$to/data/local/tmp/mutex_fixture"
}
# run ROOT NAME EXPECT_NATIVE(yes|no) [ENV...] -- [EMULATOR ARGS...]
run() {
    local at=$1 name=$1-$2 expect=$3; shift 3
    local -a env_args=()
    while [[ "$1" != -- ]]; do env_args+=("$1"); shift; done
    shift
    local log=$work/$name.log rc=0 entries
    env -u BIFROST_ROOT "${env_args[@]}" timeout -s KILL 120 "$emu" --verbose "$@" --android-runtime --rootfs "$work/$at" \
        /data/local/tmp/mutex_fixture > "$log" 2>&1 || rc=$?
    if ((rc != 0)) || ! grep -qE '^android_bionic_mutex: [0-9]+ checks: ALL PASS$' "$log" || grep -qE 'Fatal signal|CANNOT LINK|\[crash\]' "$log"; then
        echo "FAIL: $name (exit $rc)"; grep -v '^\[JIT\]' "$log" | tail -20; exit 1
    fi
    entries=$(sed -n 's/.*native mutex entries: \([0-9]*\).*/\1/p' "$log" | tail -1)
    if [[ "$expect" == yes ]] && ((${entries:-0} < 2)); then
        echo "FAIL: $name: no native entry"; grep 'native mutexes' "$log" || true; exit 1
    elif [[ "$expect" == no ]] && ((${entries:-0} != 0)); then
        echo "FAIL: $name: $entries native entries where there must be none"; exit 1
    fi
    echo "$name: ALL PASS, ${entries:-0} native entries"
}

root fetched "$runtime"
roots=(fetched)
if [[ -f "$image/$bionic/libc.so" ]]; then root image "$image"; roots+=(image); else echo "SKIP: no system image at $image"; fi
fast_time=$repo/build/android-bionic-time/libc.so
if [[ -f "$fast_time" && ${#roots[@]} == 2 ]]; then root fast-time "$image" "$fast_time"; roots+=(fast-time); else echo "SKIP: no $fast_time"; fi
for at in "${roots[@]}"; do run "$at" jit yes --; done
run fetched off no BIFROST_NO_NATIVE_MUTEX=1 --
run fetched no-native-libc no BIFROST_NO_NATIVE_LIBC=1 --
run fetched checked-accesses yes BIFROST_LAZY_TAG=0 --
run fetched table-returns yes BIFROST_NO_RETURN_RING=1 --
run fetched interpreter no -- --no-jit
if [[ -n "${BENCH:-}" ]]; then
    bench() { env -u BIFROST_ROOT "$@" "$emu" --android-runtime --rootfs "$work/${roots[-1]}" /data/local/tmp/mutex_fixture bench 2> /dev/null; }
    echo "native path off:"; bench BIFROST_NO_NATIVE_MUTEX=1
    echo "native path on:"; bench
fi
echo "android_native_mutex: ALL PASS"
