#!/usr/bin/env bash
# Runs the JIT fixtures (Tests/Unit/jit_*.c) on frost-run, the CPU core's own runner, once with the JIT and once
# with the interpreter. A fixture passes when it exits 0, as in verify_jit.sh. Usage: test_frost_run.sh FROST_RUN
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
runner=${1:?usage: test_frost_run.sh FROST_RUN [FIXTURE_DIR]}
fixtures=${2:-$repo/Tests/Unit}
[[ "$runner" = /* ]] || runner="$PWD/$runner"

# Fixtures that need more of Linux than frost-run provides. bifrost-emu runs them (verify_jit.sh, run_tests.sh).
needs_bifrost=(
    # a signal delivered to the fixture's own handler
    jit_addsub_sp_operand jit_extra_pins jit_flags_exit_dead jit_guard_stubs jit_host_fault jit_late_registers jit_ld1r jit_ldapur
    jit_llsc_native jit_loop_copy jit_mt_compile jit_native_libc jit_neon_cmp jit_nzcv_fault jit_pin_inplace jit_reg_pass
    jit_selfloop_pins jit_side_exit jit_simd_base_forms jit_simd_recip jit_simd_reserved_forms
    jit_unallocated_dp_register jit_unallocated_encodings jit_wild_pointer jit_window_bounds
    # fork, interval timers or userfaultfd
    jit_cache_generations jit_interp_exit jit_unmap_reuse_race
    # a load address and a cache directory (test_jit_disk_cache.sh)
    jit_disk_cache_order jit_disk_cache_relocated
)
# Arguments that skip the part of a fixture that needs signal delivery.
declare -A fixture_args=([jit_android_semantics]=no-trap [jit_neon_struct]=no-fault [jit_fp_accumulator]=no-fault [jit_fp_runs]=no-fault [jit_simd_fp_runs]=no-fault)

logs=$(mktemp -d)
trap 'rm -rf -- "$logs"' EXIT
jobs_file="$logs/jobs"
failed=0
count=0
shopt -s nullglob
for source in "$fixtures"/jit_*.c; do
    name=$(basename "${source%.c}")
    fixture="${source%.c}.elf"
    [[ " ${needs_bifrost[*]} " == *" $name "* ]] && continue
    if [[ ! -f "$fixture" || "$source" -nt "$fixture" ]]; then
        echo "FAIL: missing/stale $fixture; run make setup-tests"; failed=1; continue
    fi
    # One job per line, no trailing blank (xargs -L joins a line that ends in one with the next).
    for mode in jit interp; do echo "$mode $name${fixture_args[$name]:+ ${fixture_args[$name]}}" >> "$jobs_file"; done
    count=$((count+1))
done
if ((count == 0)); then echo 'FAIL: no JIT fixtures to run'; exit 1; fi

run_one() {
    local mode=$1 name=$2 flag=() rc=0
    shift 2
    [[ "$mode" == interp ]] && flag=(--no-jit)
    timeout -k 5 120 "$runner" "${flag[@]}" "$fixtures/$name.elf" "$@" </dev/null >"$logs/$name.$mode.log" 2>&1 || rc=$?
    if ((rc != 0)); then
        echo "FAIL: $name ($mode), exit=$rc"
        tail -20 "$logs/$name.$mode.log"
    fi
}
export -f run_one
export runner logs fixtures
xargs -P "$(nproc)" -L1 bash -c 'run_one "$@"' _ < "$jobs_file" > "$logs/failures"
if [[ -s "$logs/failures" ]]; then cat "$logs/failures"; failed=1; fi
runs=("$logs"/*.log)
if ((${#runs[@]} != 2 * count)); then echo "FAIL: ${#runs[@]} runs for $count fixtures in two modes"; failed=1; fi
((failed == 0)) || exit 1
echo "frost-run passed: $count JIT fixtures with the JIT and the interpreter (${#needs_bifrost[@]} need bifrost-emu)."
