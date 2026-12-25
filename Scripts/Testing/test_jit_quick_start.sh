#!/usr/bin/env bash
# Quick start (BIFROST_QUICK_START=1, off by default; External/frostjit/Docs/JIT.md): a new block is translated without IR first, and again with
# Carry once it has run BIFROST_CARRY_AFTER times. The fixtures check their own results; here they run with new code only (a count no block
# reaches), with an early promotion and with the usual one. The -v statistics must show such blocks with the switch and no line about them
# without it, with BIFROST_QUICK_START=0, and no blocks without Carry, which would never replace them.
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
    if ((rc != 0)) || ! grep -qE 'PASS|checks passed' "$log"; then echo "FAIL $name (exit $rc)"; grep -v '^\[JIT\]' "$log" | tail -5; return 1; fi
    if [[ $want == some ]] && ((${count:-0} < 1)) || [[ $want == none ]] && ((${count:-0} > 0)); then
        echo "FAIL $name: ${count:-no} quick blocks, wanted $want"; return 1
    fi
    echo "PASS $name (${count:-0} quick blocks)"
}
jobs=()
start() { run "$@" & jobs+=($!); }
start off jit_return_ring none
start zero jit_return_ring none BIFROST_QUICK_START=0
start no-carry jit_return_ring none BIFROST_QUICK_START=1 BIFROST_CARRY=0
for fixture in jit_return_ring jit_late_registers jit_nzcv_fault jit_carry_follow jit_memory_guard_address jit_wild_pointer jit_ldp_stp jit_flags_exit_dead jit_flags_overwrite jit_ccmp jit_csel jit_extend jit_bfm_masks jit_maddl jit_shift_register jit_cache_invalidation jit_mt_compile jit_mt_loops; do
    name=${fixture/:/-}
    start "$name-new" "$fixture" some BIFROST_QUICK_START=1 BIFROST_CARRY_AFTER=1000000000
    start "$name-early" "$fixture" some BIFROST_QUICK_START=1 BIFROST_CARRY_AFTER=32
    start "$name" "$fixture" some BIFROST_QUICK_START=1
done
fail=0
for job in "${jobs[@]}"; do wait "$job" || fail=1; done
((fail == 0)) || exit 1
echo "jit_quick_start: ALL PASS"
