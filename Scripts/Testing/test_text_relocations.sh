#!/usr/bin/env bash
# A library whose code holds an address (a text relocation) works, linked in and opened at run time, and afterwards no
# guest memory is writable and executable, under the guest's own linker and the built-in one.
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

WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-text-relocations.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
SRC=Tests/Apps/text_relocations.c

build_library() {  # name, value
    "$AARCH64_CC" -O2 -shared -fPIC -DFUNCTION="$1_value" -DVALUE="$2" -Wl,-z,notext -Wl,-soname,"lib$1.so" \
        -o "$WORK/lib$1.so" "$SRC" 2> "$WORK/build.log" || { cat "$WORK/build.log" >&2; exit 1; }
}
build_library linked 42
build_library opened 43
"$AARCH64_CC" -O2 -fPIE -pie -o "$WORK/prog" "$SRC" "$WORK/liblinked.so" -ldl -Wl,-rpath,'$ORIGIN'

for flags in --native-ld "--native-ld --no-jit" "" --no-jit; do
    status=0
    # shellcheck disable=SC2086
    env -u BIFROST_ROOT timeout -s KILL 20 "$EMU" $flags "$WORK/prog" "$WORK/libopened.so" > "$WORK/out.log" 2>&1 || status=$?
    if grep -q 'cannot find the C library' "$WORK/out.log"; then
        echo "text_relocations: no glibc rootfs, skipped"
        exit 77
    fi
    if [[ $status != 0 ]] || ! grep -q '^linked=42 opened=43$' "$WORK/out.log" || ! grep -q '^maps=ok$' "$WORK/out.log"; then
        cat "$WORK/out.log" >&2
        echo "FAIL: ${flags:-default}: status $status" >&2
        exit 1
    fi
done
echo "text_relocations: ALL PASS"
