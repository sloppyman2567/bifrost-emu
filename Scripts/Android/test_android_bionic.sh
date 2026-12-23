#!/usr/bin/env bash
# Exercise real Bionic/linker64. Fetch the pinned fixture separately.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
cd "$repo"
emu=${BIFROST_EMU:-$repo/bifrost-emu}
runtime=${BIFROST_ANDROID_ROOT:-$repo/Tools/android-runtime/rootfs}
task_tmp=$(mktemp -d /tmp/bifrost-bionic-test.XXXXXX)
trap 'rm -rf -- "$task_tmp"' EXIT
python3 Tools/Android/fetch-android-runtime.py --destination "$runtime"
clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -ffreestanding -fPIE -pie -O2 \
    -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 \
    -Wl,-rpath,/apex/com.android.runtime/lib64/bionic -Wl,--allow-shlib-undefined \
    Tests/Unit/android_bionic_start.S Tests/Unit/android_bionic_bootstrap.c \
    "$runtime/apex/com.android.runtime/lib64/bionic/libc.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libdl.so" \
    -o "$runtime/data/local/tmp/bootstrap"
for aslr in fixed random; do
    settings=()
    [[ "$aslr" != fixed ]] || settings=(BIFROST_NO_ASLR=1)
    for mode in jit interp; do
        args=()
        [[ "$mode" != interp ]] || args=(--no-jit)
        for services in off on; do
            service_args=()
            service_env=(BIFROST_GUEST_ENV=BIFROST_ANDROID_DEVICE_TEST=1)
            if [[ "$services" == on ]]; then
                service_args=(--android-services)
                service_env=('BIFROST_GUEST_ENV=BIFROST_ANDROID_DEVICE_TEST=1;BIFROST_ANDROID_SERVICES_TEST=1')
            fi
            log="$task_tmp/$aslr-$mode-$services.log"
            env -u BIFROST_ROOT -u BIFROST_NO_ASLR -u BIFROST_ANDROID_SERVICES_TEST \
                BIFROST_ANDROID_DEVICE_TEST=1 "${settings[@]}" "${service_env[@]}" timeout -s KILL 30 \
                "$emu" "${args[@]}" "${service_args[@]}" --android-runtime --rootfs "$runtime" \
                /data/local/tmp/bootstrap > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
            grep -qE '^android_bionic_bootstrap: ALL PASS$' "$log" || { cat "$log" >&2; exit 1; }
            grep -qE '^Bionic: Binder device and prctl passed$' "$log" || { cat "$log" >&2; exit 1; }
            if grep -qE 'Fatal signal|CANNOT LINK|\[crash\]' "$log"; then cat "$log" >&2; exit 1; fi
            echo "Bionic bootstrap: $aslr $mode services=$services passed"
        done
    done
done
# Managed libaaudio adapter: data callbacks on the adapter's own Bionic thread.
python3 Tools/Android/build-android-adapters.py --runtime-root "$runtime" >/dev/null
mkdir -p "$runtime/data/local/tmp/aaudio"
cp build/android-adapters/managed/libaaudio.so "$runtime/data/local/tmp/aaudio/"
clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -fPIE -pie -O2 \
    -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 \
    -Wl,-rpath,/data/local/tmp/aaudio:/apex/com.android.runtime/lib64/bionic \
    -Wl,--allow-shlib-undefined \
    -mno-outline-atomics Tests/Unit/android_bionic_start.S Tests/Unit/android_aaudio_thread.c \
    "$runtime/data/local/tmp/aaudio/libaaudio.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libc.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libdl.so" \
    -o "$runtime/data/local/tmp/aaudio_thread"
for mode in jit interp; do
    args=()
    [[ "$mode" != interp ]] || args=(--no-jit)
    log="$task_tmp/aaudio-$mode.log"
    env -u BIFROST_ROOT SDL_AUDIODRIVER=dummy \
        timeout -s KILL 60 "$emu" "${args[@]}" --android-runtime --rootfs "$runtime" \
        /data/local/tmp/aaudio_thread > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
    grep -qE '^android_aaudio_thread: ALL PASS$' "$log" || { cat "$log" >&2; exit 1; }
    if grep -qE 'Fatal signal|CANNOT LINK|\[crash\]' "$log"; then cat "$log" >&2; exit 1; fi
    echo "Bionic AAudio callback thread: $mode passed"
done
# Managed libOpenSLES adapter: PCM buffer-queue players over managed libaaudio.
# The fixture compiles against the pinned Bionic and AOSP wilhelm headers.
cp build/android-adapters/managed/libOpenSLES.so "$runtime/data/local/tmp/aaudio/"
mapfile -t headers < <(python3 -c 'import sys; from pathlib import Path
sys.path.insert(0, "Tools/Android")
from android_guest_dependencies import prepare_headers
print("\n".join(prepare_headers(Path(sys.argv[1]))))' "$task_tmp/headers")
clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -fPIE -pie -O2 -Wall -Wextra \
    -Wno-deprecated-declarations "${headers[@]}" \
    -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 \
    -Wl,-rpath,/data/local/tmp/aaudio:/apex/com.android.runtime/lib64/bionic \
    -Wl,--allow-shlib-undefined \
    -mno-outline-atomics Tests/Unit/android_bionic_start.S Tests/Unit/android_opensles_player.c \
    "$runtime/data/local/tmp/aaudio/libOpenSLES.so" "$runtime/data/local/tmp/aaudio/libaaudio.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libc.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libm.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libdl.so" \
    -o "$runtime/data/local/tmp/opensles_player"
for mode in jit interp; do
    args=()
    [[ "$mode" != interp ]] || args=(--no-jit)
    log="$task_tmp/opensles-$mode.log"
    env -u BIFROST_ROOT SDL_AUDIODRIVER=dummy \
        timeout -s KILL 60 "$emu" "${args[@]}" --android-runtime --rootfs "$runtime" \
        /data/local/tmp/opensles_player > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
    grep -qE '^android_opensles_player: ALL PASS$' "$log" || { cat "$log" >&2; exit 1; }
    if grep -qE 'Fatal signal|CANNOT LINK|\[crash\]' "$log"; then cat "$log" >&2; exit 1; fi
    echo "Bionic OpenSL ES player: $mode passed"
done
# The Vulkan driver module, called as Android's loader calls it.
cp build/android-adapters/managed/vulkan.bifrost.so "$runtime/data/local/tmp/aaudio/"
clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -ffreestanding -fPIE -pie -O2 -Wall -Wextra \
    -IInclude -IThirdParty/VulkanHeaders/include \
    -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 \
    -Wl,-rpath,/data/local/tmp/aaudio:/apex/com.android.runtime/lib64/bionic -Wl,--allow-shlib-undefined \
    -mno-outline-atomics Tests/Unit/android_bionic_start.S Tests/Unit/android_vulkan_hal.c \
    "$runtime/data/local/tmp/aaudio/vulkan.bifrost.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libc.so" \
    -o "$runtime/data/local/tmp/vulkan_hal"
for mode in jit interp; do
    args=()
    [[ "$mode" != interp ]] || args=(--no-jit)
    log="$task_tmp/vulkan-hal-$mode.log"
    status=0
    env -u BIFROST_ROOT timeout -s KILL 60 "$emu" "${args[@]}" --android-runtime --rootfs "$runtime" \
        /data/local/tmp/vulkan_hal > "$log" 2>&1 || status=$?
    if [[ "$status" == 77 ]]; then echo "Bionic Vulkan driver module: $mode SKIP (no Vulkan 1.3 driver)"; continue; fi
    [[ "$status" == 0 ]] && grep -qE '^android_vulkan_hal: ALL PASS$' "$log" || { cat "$log" >&2; exit 1; }
    if grep -qE 'Fatal signal|CANNOT LINK|\[crash\]' "$log"; then cat "$log" >&2; exit 1; fi
    echo "Bionic Vulkan driver module: $mode passed"
done
# Images without a linker64 PT_INTERP run themselves with AT_BASE 0 (a static executable, or linker64
# as the program), both as the bootstrap program and through execve from a Bionic process.
clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -static -O2 -Wl,-z,max-page-size=16384 \
    Tests/Unit/android_static_image.S -o "$runtime/data/local/tmp/android_static_image"
clang --target=aarch64-linux-android35 -fuse-ld=lld -nostdlib -ffreestanding -fPIE -pie -O2 \
    -Wl,-z,max-page-size=16384 -Wl,--dynamic-linker=/system/bin/linker64 \
    -Wl,-rpath,/apex/com.android.runtime/lib64/bionic -Wl,--allow-shlib-undefined \
    Tests/Unit/android_bionic_start.S Tests/Unit/android_noninterp_exec.c \
    "$runtime/apex/com.android.runtime/lib64/bionic/libc.so" \
    "$runtime/apex/com.android.runtime/lib64/bionic/libdl.so" \
    -o "$runtime/data/local/tmp/android_noninterp_exec"
for mode in jit interp; do
    args=()
    [[ "$mode" != interp ]] || args=(--no-jit)
    run_noninterp() {
        env -u BIFROST_ROOT timeout -s KILL 60 "$emu" "${args[@]}" --android-runtime --rootfs "$runtime" "$@"
    }
    log="$task_tmp/noninterp-static-$mode.log"
    status=0
    run_noninterp /data/local/tmp/android_static_image > "$log" 2>&1 || status=$?
    [[ "$status" == 7 ]] && grep -qE '^android_static_image: ran without PT_INTERP$' "$log" || { cat "$log" >&2; exit 1; }
    log="$task_tmp/noninterp-linker-$mode.log"
    run_noninterp /system/bin/linker64 /data/local/tmp/android_noninterp_exec child > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
    grep -qE '^android_noninterp_exec: linker64 loaded its program$' "$log" || { cat "$log" >&2; exit 1; }
    log="$task_tmp/noninterp-exec-$mode.log"
    run_noninterp /data/local/tmp/android_noninterp_exec > "$log" 2>&1 || { cat "$log" >&2; exit 1; }
    grep -qE '^android_noninterp_exec: ALL PASS$' "$log" || { cat "$log" >&2; exit 1; }
    if grep -qE 'Fatal signal|CANNOT LINK|\[crash\]|requires a Bionic linker64' "$log" "$task_tmp"/noninterp-*-"$mode".log; then
        cat "$log" >&2; exit 1
    fi
    echo "Bionic images without PT_INTERP: $mode passed"
done
