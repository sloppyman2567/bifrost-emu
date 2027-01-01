#!/usr/bin/env bash
# Presentation-clock, overlay/sensor and guest title/log regression. UI placement is a desktop check.
set -euo pipefail
# run_tests.sh names the emulator under test in BIFROST_EMU, possibly relative to the caller's directory.
EMU=${BIFROST_EMU:-${EMU:-}}
[[ -z $EMU || $EMU = /* ]] || EMU="$PWD/$EMU"
cd "$(dirname "$0")/../.."
EMU=${EMU:-./bifrost-emu}
TASK_TMP=$(mktemp -d)
trap 'rm -rf "$TASK_TMP"' EXIT
compile() { ${CXX:-g++} -std=c++20 -pthread -IInclude -ISource -IExternal/frostjit/Include -IExternal/frostjit/Source -IThirdParty/VulkanHeaders/include "$@"; }
# Waits for every job started so far and fails if one of them did.
finish_jobs() { local job failed=0; for job in $(jobs -p); do wait "$job" || failed=1; done; return "$failed"; }
display=Source/System/Graphics/Display
for part in WindowStats GraphicsCard HostSensors StatsOverlay Benchmark; do
    compile -c "$display/$part.cpp" -o "$TASK_TMP/$part.o" &
done
for source in Core/FrameTrace Core/CpuProfile Core/CpuSamples Core/FunctionNames Syscalls/SyscallNames; do
    compile -c "Source/System/$source.cpp" -o "$TASK_TMP/${source#*/}.o" &
done
for part in clock overlay benchmark frames cpu nvml; do
    compile -c "Tests/Unit/window_stats_$part.cpp" -o "$TASK_TMP/test-$part.o" &
done
finish_jobs
for part in clock overlay benchmark frames cpu nvml; do
    compile "$TASK_TMP/test-$part.o" "$TASK_TMP"/{WindowStats,GraphicsCard,HostSensors,StatsOverlay,Benchmark,FrameTrace,CpuProfile,CpuSamples,FunctionNames,SyscallNames}.o -ldl -o "$TASK_TMP/run-$part"
done
"$TASK_TMP/run-clock"
"$TASK_TMP/run-overlay"
"$TASK_TMP/run-benchmark" "$TASK_TMP"
"$TASK_TMP/run-frames"
"$TASK_TMP/run-cpu" || [[ $? -eq 77 ]]  # 77: this kernel lets no program sample itself
mkdir "$TASK_TMP/nvml"
${CXX:-g++} -std=c++20 -pthread -shared -fPIC -DBIFROST_NVML_FIXTURE \
    Tests/Unit/window_stats_nvml.cpp -o "$TASK_TMP/nvml/libnvidia-ml.so.1"
${CXX:-g++} -std=c++20 -pthread -shared -fPIC -DBIFROST_NVML_FIXTURE -DBIFROST_NVML_ONLY_MEMORY \
    Tests/Unit/window_stats_nvml.cpp -o "$TASK_TMP/nvml/memory-only.so"
# The fixture supplies EGL and GL; stub the Vulkan name fallback to avoid probing the host.
for name in EGL GL vulkan; do ln -s libnvidia-ml.so.1 "$TASK_TMP/nvml/lib${name}.so.1"; done
LD_LIBRARY_PATH="$TASK_TMP/nvml" timeout 15s "$TASK_TMP/run-nvml" "$TASK_TMP/nvml/libnvidia-ml.so.1" "$TASK_TMP/nvml/memory-only.so"
make cross SRC=Tests/Apps/test_window_stats.c OUT=Tests/Apps/test_window_stats.elf > "$TASK_TMP/build.log" 2>&1
# The probes spend their time waiting, so they all run at once, each with a log of its own. Nothing here looks at the
# desktop: SDL's offscreen driver keeps the windows away from it.
export SDL_VIDEODRIVER=${SDL_VIDEODRIVER:-offscreen}
names=() pids=()
probe() {  # NAME [VARIABLE=VALUE ...] EMULATOR ARGUMENT ...
    env "${@:2}" > "$TASK_TMP/$1.log" 2>&1 &
    names+=("$1") pids+=("$!")
}
guest=Tests/Apps/test_window_stats.elf
# Override inherited diagnostics so each invocation checks a distinct mode. Stats are opt-in: the guest's
# title stays its own until --window-stats (or a mode) asks for them.
unset BIFROST_WINDOW_STATS BIFROST_WINDOW_STATS_TITLE BIFROST_WINDOW_STATS_MODE
export BIFROST_WINDOW_STATS_WINDOW=0 BIFROST_WINDOW_STATS_OVERLAY=0 BIFROST_RENDER_LOG=1
probe default "$EMU" "$guest"
probe env-mode BIFROST_WINDOW_STATS_MODE=1 "$EMU" "$guest"  # in the environment a mode only picks a layout; it does not turn stats on
probe env-disabled BIFROST_WINDOW_STATS=0 "$EMU" "$guest"
probe title BIFROST_WINDOW_STATS=0 "$EMU" --window_stats "$guest" title
# Modes: 1/minimal and 2/normal show the title; 3/overlay leaves it alone (the overlay needs an Android window).
for mode in 1 minimal 2 normal; do
    probe "mode-$mode" "$EMU" --window-stats-mode "$mode" "$guest" title
done
probe mode-equals "$EMU" --window-stats-mode=minimal "$guest" title
for mode in 3 overlay; do
    probe "mode-$mode" "$EMU" --window-stats-mode "$mode" "$guest"
done
# --no-window-stats disables every display explicitly; it ends the stats whether it comes before or after a mode.
probe mode-off "$EMU" --window-stats-mode 2 --no-window-stats "$guest"
probe off-mode "$EMU" --no-window-stats --window-stats-mode 2 "$guest"
probe disabled "$EMU" --window-stats --no-window-stats-title --no-render-log "$guest"
probe all-disabled "$EMU" --no-window-stats "$guest"
failed=0
for i in "${!names[@]}"; do
    rc=0
    wait "${pids[$i]}" || rc=$?
    if [[ $rc == 0 ]] && grep -qE 'window_stats: ALL PASS' "$TASK_TMP/${names[$i]}.log"; then continue; fi
    printf '%s: exit code %s\n' "${names[$i]}" "$rc"
    cat "$TASK_TMP/${names[$i]}.log"
    [[ $failed != 0 ]] || failed=$rc
    [[ $failed != 0 ]] || failed=1
done
[[ $failed == 0 ]] || exit "$failed"
[[ $(grep -cE '^\[render\]' "$TASK_TMP/default.log") == 2 ]]
grep -qE 'idle 0.0 FPS' "$TASK_TMP/title.log"
if grep -qE '^\[render\]' "$TASK_TMP/disabled.log"; then cat "$TASK_TMP/disabled.log"; exit 1; fi
if "$EMU" --window-stats-mode loud "$guest" > "$TASK_TMP/bad-mode.log" 2>&1; then
    cat "$TASK_TMP/bad-mode.log"; exit 1
fi
grep -qE 'takes 1 \(minimal\), 2 \(normal\) or 3 \(overlay\)' "$TASK_TMP/bad-mode.log"
printf 'window_stats regression: ALL PASS\n'
