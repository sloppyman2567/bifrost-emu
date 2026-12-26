#!/usr/bin/env bash
# Regions (BIFROST_REGIONS=1, off by default; External/frostjit/Docs/JIT.md): a promoted block that keeps running goes on through several calls,
# their returns and the usual target of an indirect branch. The fixtures check their own results; here they run with thresholds low enough for
# regions to form, as they are, with IR validation, without register passing and without the return ring. The -v statistics must show regions with
# the switch and none without it or with BIFROST_REGIONS=0. jit_late_registers and jit_return_ring are about what only a region does: constants
# that the exits write, and host return addresses that follow the path.
# jit_region_vote has one hot loop that must become a region, and with `rarely` or `even` one that must not. With `back` its regions must be short.
# With `out` regions follow a return out of the block, and with `out-mt`, beside a second thread, none does.
set -euo pipefail
REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
[[ $EMU = /* ]] || EMU="$PWD/$EMU"
UNIT="$REPO_ROOT/External/frostjit/Tests/Unit"
[[ -x "$EMU" ]] || { echo "missing: $EMU" >&2; exit 2; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
# run NAME FIXTURE[:ARG] WANT(some|none|short) [ENV...]
run() {
    local name=$1 fixture=${2%%:*} arg="" want=$3 log="$work/$1.log" rc=0 count length
    [[ $2 != *:* ]] || arg=${2#*:}
    shift 3
    [[ -f "$UNIT/$fixture.elf" ]] || { echo "FAIL $name: no $fixture.elf"; return 1; }
    env -u BIFROST_ROOT -u BIFROST_REGIONS -u BIFROST_CARRY -u BIFROST_NO_CHAIN -u BIFROST_NO_CHAIN_SKIP BIFROST_CARRY_AFTER=32 \
        BIFROST_REGION_AFTER=128 "$@" timeout -s KILL 60 "$EMU" -v "$UNIT/$fixture.elf" ${arg:+"$arg"} > "$log" 2>&1 || rc=$?
    count=$(sed -n 's/^\[JIT\] regions: \([0-9]*\),.*/\1/p' "$log" | tail -1)
    if ((rc != 0)) || ! grep -q 'ALL PASS' "$log"; then echo "FAIL $name (exit $rc)"; grep -v '^\[JIT\]' "$log" | tail -5; return 1; fi
    length=$(sed -n 's/^\[JIT\] regions: [0-9]*, guest instructions \([0-9]*\),.*/\1/p' "$log" | tail -1)
    if [[ $want == short ]] && ((${count:-0} < 1 || ${length:-0} > 32 * ${count:-0})); then
        echo "FAIL $name: ${count:-no} regions of ${length:-no} instructions together, wanted at most 32 each"; return 1
    fi
    if [[ $want == some ]] && ((${count:-0} < 1)) || [[ $want == none && $count != 0 ]]; then
        echo "FAIL $name: ${count:-no} regions, wanted $want"; return 1
    fi
    echo "PASS $name (${count} regions)"
}
jobs=()
start() { run "$@" & jobs+=($!); }
start off jit_return_ring none
start zero jit_return_ring none BIFROST_REGIONS=0
start vote-rarely jit_region_vote:rarely none BIFROST_REGIONS=1
start vote-even jit_region_vote:even none BIFROST_REGIONS=1 BIFROST_QUICK_START=0  # its counts find the code behind the branch, which may be one
start vote-back jit_region_vote:back short BIFROST_REGIONS=1
start vote-out jit_region_vote:out some BIFROST_REGIONS=1
start vote-out-mt jit_region_vote:out-mt none BIFROST_REGIONS=1
for fixture in jit_return_ring jit_return_ring:single jit_late_registers jit_late_registers:single jit_nzcv_fault jit_carry_follow jit_region_vote; do
    name=${fixture/:/-}
    start "$name" "$fixture" some BIFROST_REGIONS=1
    start "$name-validated" "$fixture" some BIFROST_REGIONS=1 BIFROST_IR_VALIDATE=1
    start "$name-no-reg-pass" "$fixture" some BIFROST_REGIONS=1 BIFROST_NO_REG_PASS=1
    start "$name-no-ring" "$fixture" some BIFROST_REGIONS=1 BIFROST_NO_RETURN_RING=1
done
fail=0
for job in "${jobs[@]}"; do wait "$job" || fail=1; done
((fail == 0)) || exit 1
echo "jit_regions: ALL PASS"
