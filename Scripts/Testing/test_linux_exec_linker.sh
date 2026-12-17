#!/usr/bin/env bash
# Normal AArch64 glibc fixtures, no downloads and no changes to the installed rootfs.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=$(realpath "${BIFROST_EMU:-$repo/bifrost-emu}")
root=$(realpath "${BIFROST_TEST_ROOTFS:-$repo/rootfs}")
cc=${AARCH64_CC:-$repo/Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc}
if [[ ! -x $emu || ! -e $root/lib/ld-linux-aarch64.so.1 ]] || ! command -v "$cc" >/dev/null; then
    echo "linux_exec_linker: skipped; provision the glibc rootfs and AArch64 compiler first"
    exit 77
fi
work=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-linux-exec.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$work/data/bifrost" "$work/home" "$work/config" "$work/cache"
ln -s "$root" "$work/data/bifrost/rootfs"
src=$repo/Tests/Apps/test_linux_exec_linker.c
"$cc" -O2 -pthread -o "$work/dynamic" "$src"
"$cc" -O2 -pthread -static -o "$work/static" "$src"
"$cc" -O2 -pthread -Wl,--dynamic-linker="$work/no-interpreter" -o "$work/missing" "$src"
# Distinct prefix so the packaged rootfs beside the main executable cannot override the test root.
cp "$emu" "$work/bifrost-emu"
run() {
    env -u BIFROST_ROOT -u BIFROST_ROOTFS_PROFILE -u LD_LIBRARY_PATH \
        HOME="$work/home" XDG_DATA_HOME="$work/data" XDG_CONFIG_HOME="$work/config" XDG_CACHE_HOME="$work/cache" \
        BIFROST_GUEST_ENV=UNRELATED=initial timeout -s KILL 15 "$work/bifrost-emu" "${flags[@]}" "$@"
}
ulimit -c 0
for engine in jit interp; do
    flags=()
    [[ $engine == jit ]] || flags+=(--no-jit)
    run "$work/dynamic" loop 3 | grep -Fx 'verified dynamic image and TLS'
    run "$work/static" fork "$work/dynamic" dynamic | grep -Fx 'verified fork parent'
    run "$work/dynamic" fork "$work/static" static | grep -Fx 'verified fork parent'
    run "$work/dynamic" roundtrip "$work/static" "$work/dynamic" | grep -Fx 'verified dynamic image and TLS'
    run "$work/dynamic" missing "$work/missing" | grep -Fx 'missing interpreter returned ENOENT to the original caller'
    if run "$work/missing" >"$work/missing.log" 2>&1 || ! grep -Fq 'cannot read guest interpreter' "$work/missing.log"; then
        cat "$work/missing.log" >&2
        exit 1
    fi
done
echo "linux_exec_linker: ALL PASS"
