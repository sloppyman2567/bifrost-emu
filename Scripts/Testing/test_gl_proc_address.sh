#!/usr/bin/env bash
# eglGetProcAddress on a PC whose driver lacks some functions: NULL for a Linux program, as the driver says, while an Android
# app still gets the EGL ones, as from Android's own libEGL.
set -euo pipefail
EMU=${BIFROST_EMU:-${EMU:-}}
[[ -z $EMU || $EMU = /* ]] || EMU="$PWD/$EMU"
cd "$(dirname "$0")/../.."
EMU=${EMU:-./bifrost-emu}
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
source=Tests/Apps/test_gl_proc_address.c
"${CC:-cc}" -shared -fPIC "$source" -ldl -o "$work/driver.so"
make cross SRC="$source" OUT="$work/guest.elf" > "$work/build.log" 2>&1 || { cat "$work/build.log"; exit 1; }
# glBlitFramebufferLayersEXT: no GL library exports it, so only eglGetProcAddress can have it.
names=(eglSetDamageRegionKHR eglDupNativeFenceFDANDROID glBlitFramebufferLayersEXT eglCreateSyncKHR glClear glNoSuchFunction)
mkdir "$work/root"
cp "$work/guest.elf" "$work/root/"
ask() { timeout 30 "$EMU" "$@" "${names[@]}" | tee "$work/answers" | paste -sd' '; }
expect() { [[ $(awk '{ print $2 }' "$work/answers" | paste -sd' ') = "$1" ]] || { echo "FAIL: expected $1"; exit 1; }; }

status=0; ask "$work/guest.elf" || status=$?
if [[ $status = 77 ]]; then echo "SKIP: no EGL"; exit 77; fi
[[ $status = 0 ]]
if ! grep -q 'eglSetDamageRegionKHR yes' "$work/answers"; then echo "SKIP: the driver has no eglSetDamageRegionKHR"; exit 77; fi
export LD_PRELOAD=$work/driver.so BIFROST_TEST_MISSING="eglSetDamageRegionKHR eglDupNativeFenceFDANDROID glBlitFramebufferLayersEXT"
ask "$work/guest.elf"; expect "no no no yes yes no"
ask --android-runtime --rootfs "$work/root" /guest.elf; expect "yes yes no yes yes no"
echo "gl proc address: ALL PASS"
