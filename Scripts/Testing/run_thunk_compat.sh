#!/usr/bin/env bash
# Deterministic guest/host ABI regressions. Requires a build with SDL2/GL.
set -euo pipefail
repo_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
emu=${BIFROST_EMU:-"$repo_dir/bifrost-emu"}
tmp_dir=$(mktemp -d)
trap 'rm -rf "$tmp_dir"' EXIT
cross_cc=${CROSS_CC:-"$repo_dir/Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc"}
make -C "$repo_dir" cross CROSS_CC="$cross_cc" \
    SRC="$repo_dir/Tests/Apps/test_thunk_compat.c" OUT="$tmp_dir/guest.elf"
"${CC:-cc}" -std=c11 -Wall -Wextra -shared -fPIC -DTHUNK_GL_PROBE \
    "$repo_dir/Tests/Apps/thunk_compat_host_probe.c" -o "$tmp_dir/gl_probe.so"
"${CC:-cc}" -std=c11 -Wall -Wextra -shared -fPIC -DTHUNK_VK_PROBE \
    "$repo_dir/Tests/Apps/thunk_compat_host_probe.c" -o "$tmp_dir/libvulkan.so.1"
for engine in jit interp; do
    options=()
    if [[ "$engine" == interp ]]; then options+=(--no-jit); fi
    env -u BIFROST_NO_THUNK_GRAPHICS BIFROST_NO_THUNK_AUDIO=1 BIFROST_NO_THUNK_DISPLAY=1 \
        SDL_VIDEODRIVER=dummy timeout 30 "$emu" "${options[@]}" "$tmp_dir/guest.elf" sdl
    env -u BIFROST_NO_THUNK_GRAPHICS BIFROST_NO_THUNK_AUDIO=1 BIFROST_NO_THUNK_DISPLAY=1 \
        LD_PRELOAD="$tmp_dir/gl_probe.so${LD_PRELOAD:+:$LD_PRELOAD}" \
        timeout 30 "$emu" "${options[@]}" "$tmp_dir/guest.elf" gl
    env -u BIFROST_NO_THUNK_GRAPHICS -u BIFROST_NO_THUNK_DISPLAY BIFROST_NO_THUNK_AUDIO=1 \
        SDL_VIDEODRIVER=dummy LD_LIBRARY_PATH="$tmp_dir${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
        timeout 30 "$emu" "${options[@]}" "$tmp_dir/guest.elf" vk
    echo "thunk compatibility: $engine passed"
done

# Two SDL performance counters occur twice in the spec. Looking up the first
# address alone wouldn't catch a duplicate trampoline shifting later IDs.
env -u BIFROST_NO_THUNK_GRAPHICS BIFROST_NO_THUNK_AUDIO=1 BIFROST_NO_THUNK_DISPLAY=1 \
    BIFROST_THUNK_TRACE=1 SDL_VIDEODRIVER=dummy timeout 30 "$emu" "$tmp_dir/guest.elf" sdl \
    2>"$tmp_dir/registry.log" || { tail -20 "$tmp_dir/registry.log" >&2; exit 1; }
awk '
    /^\[thunk\] registered / {
        if (++seen[$3] > 1) { print "duplicate trampoline:", $3; failed = 1 }
    }
    END {
        if (!seen["libSDL2.so:SDL_GetPerformanceCounter"] || !seen["libSDL2-2.0.so.0:SDL_GetPerformanceCounter"] ||
            !seen["libSDL2.so:SDL_GetPerformanceFrequency"] || !seen["libSDL2-2.0.so.0:SDL_GetPerformanceFrequency"]) {
            print "missing SDL performance counter alias"; failed = 1
        }
        exit failed
    }
' "$tmp_dir/registry.log"
