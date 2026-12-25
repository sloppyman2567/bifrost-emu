#!/usr/bin/env bash
# Bionic's sincosf under linker64: FrostJIT does the call for ordinary angles itself (External/frostjit/Source/FrostJIT/CodeGen/Native/
# NativeSinCos.cpp) in the builds of Bionic it knows. The fixture must print the same results, bit for bit, with that on, off and in the
# interpreter, for the fetched Bionic and the system image's. A Bionic nobody has read yet fails the test. Needs clang, lld and the pinned
# runtime. ALL=1 tries every angle of the native range (about 10 seconds); BENCH=1 prints speeds as well.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
emu=${BIFROST_EMU:-$repo/bifrost-emu}
runtime=${BIFROST_ANDROID_ROOT:-$repo/Tools/android-runtime/rootfs}
image=$repo/build/android-framework/rootfs
work=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-android-native-sincosf.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
python3 Tools/Android/fetch-android-runtime.py --destination "$runtime" > /dev/null
bionic=apex/com.android.runtime/lib64/bionic
step=4099
[[ -z "${ALL:-}" ]] || step=1

# root NAME FROM: a small guest root with linker64 and Bionic from FROM, and the fixture linked against them
root() {
    local to=$work/$1 from=$2
    mkdir -p "$to/system/bin" "$to/$bionic" "$to/data/local/tmp" "$to/dev" "$to/proc"
    cp -L "$from/system/bin/linker64" "$to/system/bin/linker64"
    cp -L "$from/$bionic/"lib{c,dl,m}.so "$to/$bionic/"
    clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -ffreestanding -fno-builtin -fPIE -pie -O2 \
        -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 -Wl,-rpath,"/$bionic" -Wl,--allow-shlib-undefined \
        Tests/Unit/android_bionic_start.S Tests/Unit/android_bionic_sincosf.c "$to/$bionic/"lib{c,m,dl}.so -o "$to/data/local/tmp/sincosf_fixture"
}
# run ROOT NAME EXPECT_NATIVE(yes|no) [ENV...] -- [EMULATOR ARGS...]: the results go to ROOT-NAME.out
run() {
    local at=$1 name=$1-$2 expect=$3; shift 3
    local -a env_args=()
    while [[ "$1" != -- ]]; do env_args+=("$1"); shift; done
    shift
    local out=$work/$name.out log=$work/$name.log rc=0 entries
    env -u BIFROST_ROOT "${env_args[@]}" timeout -s KILL 120 "$emu" --verbose "$@" --android-runtime --rootfs "$work/$at" \
        /data/local/tmp/sincosf_fixture "$step" > "$out" 2> "$log" || rc=$?
    if ((rc != 0)) || ! grep -qx 'android_bionic_sincosf: ALL PASS' "$out"; then
        echo "FAIL: $name (exit $rc)"; grep FAIL "$out" || grep -v '^\[JIT\]' "$log" | tail -20; exit 1
    fi
    entries=$(sed -n 's/.*native sincosf entries: \([0-9]*\).*/\1/p' "$log" | tail -1)
    if [[ "$expect" == yes ]] && ((${entries:-0} < 1)); then
        echo "FAIL: $name: no native entry"; grep 'native sincosf' "$log" || true; exit 1
    elif [[ "$expect" == no ]] && ((${entries:-0} != 0)); then
        echo "FAIL: $name: $entries native entries where there must be none"; exit 1
    fi
    if ! cmp -s "$out" "$work/fetched-off.out"; then
        echo "FAIL: $name: other results than the guest's code"; diff "$work/fetched-off.out" "$out" | head -10 || true; exit 1
    fi
    echo "$name: ALL PASS, ${entries:-0} native entries"
}

native=yes
grep -qw fma /proc/cpuinfo || native=no
root fetched "$runtime"
run fetched off no BIFROST_NO_NATIVE_LIBC=1 --
run fetched jit "$native" --
run fetched checked-accesses "$native" BIFROST_LAZY_TAG=0 --
run fetched table-returns "$native" BIFROST_NO_RETURN_RING=1 --
if [[ -f "$image/$bionic/libm.so" ]]; then root image "$image"; run image jit "$native" --; else echo "SKIP: no system image at $image"; fi
[[ -n "${ALL:-}" ]] || run fetched interpreter no -- --no-jit
if [[ -n "${BENCH:-}" ]]; then
    bench() { env -u BIFROST_ROOT "$@" "$emu" --android-runtime --rootfs "$work/fetched" /data/local/tmp/sincosf_fixture bench 2> /dev/null; }
    echo "native path off:"; bench BIFROST_NO_NATIVE_LIBC=1
    echo "native path on:"; bench
fi
echo "android_native_sincosf: ALL PASS"
