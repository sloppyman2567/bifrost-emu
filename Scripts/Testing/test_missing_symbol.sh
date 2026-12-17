#!/usr/bin/env bash
# A strong function that no loaded library defines is named when it is called (status 127, as ld.so does), through a
# PLT slot, a data word and a dlopen'ed library. A program that never calls it, and a weak reference, are unaffected.
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$REPO_ROOT"

EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
AARCH64_CC=${AARCH64_CC:-"$REPO_ROOT/Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc"}
if [[ ! -x "$AARCH64_CC" ]]; then
    if command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
        AARCH64_CC=$(command -v aarch64-linux-gnu-gcc)
    else
        echo "AArch64 GCC not found; set AARCH64_CC" >&2
        exit 2
    fi
fi
if [[ ! -x "$EMU" ]]; then
    echo "emulator not found: $EMU (set BIFROST_EMU)" >&2
    exit 2
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-missing-symbol.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
mkdir "$WORK/link"
printf 'HAVE_1 { global: present; gone; gone_too; gone_weak; local: *; };\n' > "$WORK/have.map"
SRC=Tests/Apps/missing_symbol.c

build_library() {
    local out=$1
    shift
    "$AARCH64_CC" -O2 -shared -fPIC -DBUILD_LIBRARY "$@" -Wl,-soname,libhave.so \
        -Wl,--version-script="$WORK/have.map" -o "$out" "$SRC"
}
# What everything is linked against, then what is "installed": the same soname without two of the functions.
build_library "$WORK/link/libhave.so" -DBUILD_FULL
build_library "$WORK/libhave.so"
"$AARCH64_CC" -O2 -shared -fPIC -DBUILD_PLUGIN -Wl,-soname,libplugin.so -o "$WORK/libplugin.so" "$SRC" "$WORK/link/libhave.so"
"$AARCH64_CC" -O2 -fPIE -pie -o "$WORK/prog" "$SRC" "$WORK/link/libhave.so" -ldl -Wl,-rpath,'$ORIGIN'

run() {  # engine flag, mode; sets status
    status=0
    env -u BIFROST_ROOT timeout -s KILL 20 "$EMU" --native-ld $1 "$WORK/prog" "$2" "$WORK/libplugin.so" > "$WORK/out.log" 2>&1 || status=$?
}
run "" idle
if grep -q 'cannot find the C library' "$WORK/out.log"; then
    echo "missing_symbol: no glibc rootfs, skipped"
    exit 77
fi

check() {  # engine flag, mode, wanted status, wanted line
    run "$1" "$2"
    if [[ $status != "$3" ]] || ! grep -q '^present=1 weak=null$' "$WORK/out.log" || ! grep -Eq "$4" "$WORK/out.log"; then
        cat "$WORK/out.log" >&2
        echo "FAIL: $2 ${1:-jit}: status $status, wanted $3 and '$4'" >&2
        exit 1
    fi
}
for engine in "" --no-jit; do
    check "$engine" idle 0 '^idle: done$'
    check "$engine" call 127 'symbol lookup error: .*/prog: undefined symbol: gone, version HAVE_1$'
    check "$engine" pointer 127 'symbol lookup error: .*/prog: undefined symbol: gone_too, version HAVE_1$'
    check "$engine" plugin 127 'symbol lookup error: .*/libplugin\.so: undefined symbol: gone, version HAVE_1$'
done
echo "missing_symbol: ALL PASS"
