#!/usr/bin/env bash
# Quick start (on by default, BIFROST_QUICK_START=0 turns it off; External/frostjit/Docs/JIT.md): a new block is translated without IR first, and
# again with Carry once it has run BIFROST_CARRY_AFTER times. The fixtures check their own results. Some run here with new code only (a count no
# block reaches), with an early promotion and with the usual one. All of them run with quick start off: most blocks of a fixture run a few times,
# so the rest of the suite reaches little of Lean's code. The -v statistics must show quick blocks by default, and none with the switch at 0 or
# without Carry, which would never replace them.
set -euo pipefail
REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
[[ $EMU = /* ]] || EMU="$PWD/$EMU"
UNIT="$REPO_ROOT/External/frostjit/Tests/Unit"
[[ -x "$EMU" ]] || { echo "missing: $EMU" >&2; exit 2; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
# run NAME FIXTURE[:ARG] WANT(some|none) [ENV...]
run() {
    local name=$1 fixture=${2%%:*} arg="" want=$3 log="$work/$1.log" rc=0 count
    [[ $2 != *:* ]] || arg=${2#*:}
    shift 3
    [[ -f "$UNIT/$fixture.elf" ]] || { echo "FAIL $name: no $fixture.elf"; return 1; }
    env -u BIFROST_ROOT -u BIFROST_QUICK_START -u BIFROST_CARRY -u BIFROST_CARRY_AFTER -u BIFROST_NO_CHAIN -u BIFROST_NO_CHAIN_SKIP \
        "$@" timeout -s KILL 60 "$EMU" -v "$UNIT/$fixture.elf" ${arg:+"$arg"} > "$log" 2>&1 || rc=$?
    count=$(sed -n 's/^\[JIT\] quick start: blocks=\([0-9]*\),.*/\1/p' "$log" | tail -1)
    # The fixtures word their success differently; every one exits with an error when a check fails.
    if ((rc != 0)) || grep -q 'FAIL' "$log"; then echo "FAIL $name (exit $rc)"; grep -v '^\[JIT\]' "$log" | tail -5; return 1; fi
    if [[ $want == some ]] && ((${count:-0} < 1)) || [[ $want == none ]] && ((${count:-0} > 0)); then
        echo "FAIL $name: ${count:-no} quick blocks, wanted $want"; return 1
    fi
    echo "PASS $name (${count:-0} quick blocks)"
}
jobs=() limit=$(nproc)
start() { run "$@" & jobs+=($!); }
start no-carry jit_return_ring none BIFROST_CARRY=0
for fixture in jit_return_ring jit_late_registers jit_nzcv_fault jit_carry_follow jit_memory_guard_address jit_wild_pointer jit_ldp_stp jit_flags_exit_dead jit_flags_overwrite jit_ccmp jit_csel jit_extend jit_bfm_masks jit_maddl jit_shift_register jit_cache_invalidation jit_mt_compile jit_mt_loops; do
    name=${fixture/:/-}
    start "$name-new" "$fixture" some BIFROST_CARRY_AFTER=1000000000
    start "$name-early" "$fixture" some BIFROST_CARRY_AFTER=32
    start "$name" "$fixture" some
done
for path in "$UNIT"/jit_*.elf; do
    fixture=$(basename "$path" .elf)
    [[ $fixture != jit_disk_cache_relocated && $fixture != jit_disk_cache_order ]] || continue  # need arguments (test_jit_disk_cache.sh)
    while (($(jobs -rp | wc -l) >= limit)); do wait -n || true; done
    start "$fixture-lean" "$fixture" none BIFROST_QUICK_START=0
done
fail=0
for job in "${jobs[@]}"; do wait "$job" || fail=1; done
((fail == 0)) || exit 1
echo "jit_quick_start: ALL PASS"
