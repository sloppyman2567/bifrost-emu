#!/usr/bin/env bash
# Carry follows the hot side of a mid-block exit (External/frostjit/Source/FrostJIT/Carry/HotSide.cpp). jit_carry_follow.elf runs loops with a forward cbnz, tbnz
# or b.ne whose direction comes from a pattern (always taken, never, only for bit 1, alternating, mostly), in phases so that a branch is flipped and
# flipped back, against C, then repeats them on four threads. It runs with BIFROST_CARRY=1, with BIFROST_NO_CARRY_FOLLOW=1, with Carry off, with
# chaining off, in the ordinary frame layout and with IR validation, all with Carry at once (BIFROST_CARRY_AFTER=0); with the feature on, the -v
# statistics must show flipped branches (otherwise the test proves nothing), and with it off none. A last run keeps Lean first, Carry when hot:
# blocks must be given Carry, and a branch must still be flipped after that. The `loop` and `loop-mt` modes run a loop that closes only through
# a followed branch, with a second block holding that branch: the branch must be flipped exactly once (a profile that counted the loop's entries
# instead of its passes, or a trip that toggled the shared decision, flips it back). The `jump` and `jump-mt` modes run a block that goes on
# through a backward jump to a call: the jump must be followed and the forward branch after the call flipped, also with BIFROST_NO_CHAIN_SKIP=1,
# where the block goes on past the call and the branch lies below the block's start.
set -euo pipefail
REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
[[ $EMU = /* ]] || EMU="$PWD/$EMU"
FIXTURE="$REPO_ROOT/External/frostjit/Tests/Unit/jit_carry_follow.elf"
for need in "$EMU" "$FIXTURE"; do [[ -e "$need" ]] || { echo "missing: $need" >&2; exit 2; }; done
fail=0
check() { if [[ $2 == "$3" ]]; then echo "PASS $1"; else echo "FAIL $1 (expected '$2', got '$3')"; fail=1; fi; }
MODE=()
run() { env -u BIFROST_ROOT -u BIFROST_CARRY -u BIFROST_CARRY_AFTER -u BIFROST_NO_CARRY_FOLLOW -u BIFROST_NO_CHAIN -u BIFROST_NO_CHAIN_SKIP "$@" timeout -s KILL 120 "$EMU" -v "$FIXTURE" "${MODE[@]}" 2>&1 || true; }
flipped() { sed -n 's/.*branches flipped=\([0-9]*\).*/\1/p' <<<"$1" | tail -1; }
passes() { grep -c 'jit_carry_follow: ALL PASS' <<<"$1" || true; }
promoted() { sed -n 's/.*given Carry=\([0-9]*\).*/\1/p' <<<"$1" | tail -1; }
followed() { sed -n 's/.*carry jumps followed: \([0-9]*\).*/\1/p' <<<"$1" | tail -1; }

out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0); check "following on: the fixture passes" 1 "$(passes "$out")"
check "following on: at least one branch is flipped" 1 "$(awk -v n="$(flipped "$out")" 'BEGIN { print (n+0 >= 1) }')"
out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_NO_CARRY_FOLLOW=1); check "following off: the fixture passes" 1 "$(passes "$out")"
check "following off: no profile, no flip" 0 "$(flipped "$out" | grep -c . || true)"
out=$(run BIFROST_CARRY=0); check "Carry off: the fixture passes" 1 "$(passes "$out")"
out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_NO_CHAIN=1); check "no chaining: the fixture passes" 1 "$(passes "$out")"
out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_NO_CHAIN_SKIP=1); check "ordinary frames: the fixture passes" 1 "$(passes "$out")"
out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_IR_VALIDATE=1); check "IR validation on: the fixture passes" 1 "$(passes "$out")"
out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_NO_REG_PASS=1); check "register passing off: the fixture passes" 1 "$(passes "$out")"
out=$(run); check "Lean first: the fixture passes" 1 "$(passes "$out")"
check "Lean first: blocks are given Carry" 1 "$(awk -v n="$(promoted "$out")" 'BEGIN { print (n+0 >= 1) }')"
check "Lean first: at least one branch is flipped" 1 "$(awk -v n="$(flipped "$out")" 'BEGIN { print (n+0 >= 1) }')"
for MODE in loop loop-mt; do
    out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0); check "$MODE: the fixture passes" 1 "$(grep -c 'jit_carry_follow loop: PASS' <<<"$out" || true)"
    check "$MODE: the branch that closes the loop is flipped once and kept" 1 "$(flipped "$out")"
    out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_NO_CHAIN=1); check "$MODE, no chaining: the fixture passes" 1 "$(grep -c 'jit_carry_follow loop: PASS' <<<"$out" || true)"
done
for MODE in jump jump-mt; do
    out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0); check "$MODE: the fixture passes" 1 "$(grep -c 'jit_carry_follow jump: PASS' <<<"$out" || true)"
    check "$MODE: a jump is followed" 1 "$(awk -v n="$(followed "$out")" 'BEGIN { print (n+0 >= 1) }')"
    check "$MODE: the branch past the backward jump is flipped" 1 "$(awk -v n="$(flipped "$out")" 'BEGIN { print (n+0 >= 1) }')"
    out=$(run BIFROST_CARRY=1 BIFROST_CARRY_AFTER=0 BIFROST_NO_CHAIN_SKIP=1); check "$MODE, ordinary frames: the fixture passes" 1 "$(grep -c 'jit_carry_follow jump: PASS' <<<"$out" || true)"
    check "$MODE, ordinary frames: a jump is followed" 1 "$(awk -v n="$(followed "$out")" 'BEGIN { print (n+0 >= 1) }')"
    check "$MODE, ordinary frames: the branch below the block's start is flipped" 1 "$(awk -v n="$(flipped "$out")" 'BEGIN { print (n+0 >= 1) }')"
    out=$(run BIFROST_CARRY=0); check "$MODE, Carry off: the fixture passes" 1 "$(grep -c 'jit_carry_follow jump: PASS' <<<"$out" || true)"
done

# A cached forward branch inside a directly chained loop must still get
# Carry, without replacing the Lean record or counting proof compiles.
cache=$(mktemp -d)
trap 'rm -rf -- "$cache"' EXIT
MODE=(loop)
cached() { run BIFROST_JIT_DISK_CACHE_DIR="$cache" BIFROST_JIT_DISK_CACHE="$1" BIFROST_CARRY=1 BIFROST_CARRY_AFTER=2048; }
for phase in record reuse verify; do
    mode=1
    [[ $phase != verify ]] || mode=verify
    out=$(cached "$mode")
    check "disk $phase: correct result" 1 "$(grep -c 'jit_carry_follow loop: PASS' <<<"$out" || true)"
    if [[ $phase != record ]]; then
        check "disk $phase: proven hits" 1 "$(grep -Ec 'disk cache: hits=[1-9].*verify_mismatches=0' <<<"$out" || true)"
    fi
    if [[ $phase == reuse ]]; then
        check "disk reuse: promoted" 1 "$(awk -v n="$(promoted "$out")" 'BEGIN { print (n+0 >= 1) }')"
        check "disk reuse: hot side followed" 1 "$(flipped "$out")"
    else
        check "disk $phase: no promotions" 0 "$(promoted "$out")"
    fi
done
# Use a separate fingerprint without an override. A warm run earns Carry;
# the next process should see the saved hint, not an executable Carry record.
for phase in seed learn replay; do
    out=$(run BIFROST_JIT_DISK_CACHE_DIR="$cache/history" BIFROST_JIT_DISK_CACHE=1 \
        BIFROST_JIT_DISK_CACHE_COMPACT_DELAY=15 BIFROST_CARRY=1)
    check "Carry history $phase: correct result" 1 "$(grep -c 'jit_carry_follow loop: PASS' <<<"$out" || true)"
    hints=$(grep -Ec 'disk Carry history: [1-9][0-9]* shorter entry budgets' <<<"$out" || true)
    if [[ $phase == replay ]]; then
        check "Carry history: a later process reads the hint" 1 "$hints"
    else
        check "Carry history $phase: no prior hint" 0 "$hints"
    fi
done
# Guard-only blocks can use the same straight-line replay prefix.
MODE=(load)
cache_load="$cache/load"
for phase in record reuse; do
    out=$(run BIFROST_JIT_DISK_CACHE_DIR="$cache_load" BIFROST_JIT_DISK_CACHE=1 BIFROST_CARRY=1 BIFROST_CARRY_AFTER=5120)
    check "disk load $phase: correct result" 1 "$(grep -c 'jit_carry_follow load: PASS' <<<"$out" || true)"
    if [[ $phase == reuse ]]; then
        check "disk load reuse: proven hits" 1 "$(grep -Ec 'disk cache: hits=[1-9].*verify_mismatches=0' <<<"$out" || true)"
        check "disk load reuse: promoted" 1 "$(awk -v n="$(promoted "$out")" 'BEGIN { print (n+0 >= 1) }')"
    fi
done
[[ $fail -eq 0 ]] && echo "jit_carry_follow: ALL PASS"
exit $fail
