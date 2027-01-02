#!/usr/bin/env bash
# ETC1/ETC2 and ASTC textures decoded by Bifrost (GraphicThunk/CompressedTextures) against the host driver's own decoder: the fixture
# prints a hash of the sampled texels for each format and upload path, and the runs must agree.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=${BIFROST_EMU:-$repo/bifrost-emu}
if [[ "$emu" != /* ]]; then emu="$PWD/$emu"; fi
fixture=$repo/Tests/Apps/test_gles_compressed.elf
if [[ ! -f "$fixture" ]]; then echo "Missing $(basename "$fixture"); build with make setup-tests" >&2; exit 1; fi
logs=$(mktemp -d /tmp/bifrost-gles-compressed-test.XXXXXX)
trap 'rm -rf -- "$logs"' EXIT

# run NAME VALUE STORED(rgba8|driver) [PROGRAM ARGUMENT]
run() {
    local name=$1 value=$2 stored=$3 rc=0
    env -u BIFROST_ROOT BIFROST_ANDROID_AMD_ETC2="$value" timeout -s KILL 50 "$emu" ${BIFROST_EMU_ARGS:-} "$fixture" ${4:-} \
        > "$logs/$name.out" 2> "$logs/$name.err" || rc=$?
    if ((rc == 77)); then cat "$logs/$name.out"; exit 77; fi
    if ((rc != 0)) || ! grep -qx 'ALL PASS' "$logs/$name.out"; then
        echo "FAIL: $name (exit $rc)"; tail -n 20 "$logs/$name.out" "$logs/$name.err"; exit 1
    fi
    if (($(grep -c "^stored .* $stored\$" "$logs/$name.err") < 7)) || grep '^stored' "$logs/$name.err" | grep -qv " $stored\$"; then
        echo "FAIL: $name: textures were not stored as expected ($stored)"; grep '^stored' "$logs/$name.err"; exit 1
    fi
    if [[ "$stored" == rgba8 ]] && grep -Eq '^renderer (AMD|ATI) ' "$logs/$name.err"; then
        echo "FAIL: $name: the renderer name still has the vendor prefix"; exit 1
    fi
    echo "$name: passed ($(grep '^renderer' "$logs/$name.err"))"
}

run driver 0 driver
run bifrost 1 rgba8
if ! diff "$logs/driver.out" "$logs/bifrost.out"; then echo "FAIL: texels differ from the driver's"; exit 1; fi
# An engine that gets some functions from eglGetProcAddress (Unreal Engine 4) is served the same.
run by_name 1 rgba8 proc
if ! diff "$logs/driver.out" "$logs/by_name.out"; then echo "FAIL: texels differ with functions from eglGetProcAddress"; exit 1; fi
# A card name the user chose (the app setting gpu_name) wins over both, and the textures are stored as before.
BIFROST_GPU_NAME="Adreno (TM) 750" run named 1 rgba8
if ! grep -qx 'renderer Adreno (TM) 750' "$logs/named.err"; then echo "FAIL: the chosen card name is not the renderer name"; exit 1; fi
if ! diff "$logs/driver.out" "$logs/named.out"; then echo "FAIL: texels differ with a chosen card name"; exit 1; fi
echo "gles_compressed: ALL PASS"
