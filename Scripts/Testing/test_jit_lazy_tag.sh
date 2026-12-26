#!/usr/bin/env bash
# Address tags stripped after a failed bound compare instead of before each one (FrostJIT::lazy_tags). The Android runtime
# compiles that way; a Linux program that enables the tagged-address ABI, as these fixtures do, keeps the early strip.
# BIFROST_LAZY_TAG=1 sends their tagged accesses, pairs, faults and closed gates through the late path, and the -v counter
# shows which path was compiled.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=${BIFROST_EMU:-$repo/bifrost-emu}
if [[ "$emu" != /* ]]; then emu="$PWD/$emu"; fi
guards=$repo/External/frostjit/Tests/Unit/jit_guard_stubs.elf
prctl=$repo/Tests/Apps/test_prctl.elf
for f in "$guards" "$prctl"; do
    if [[ ! -f "$f" ]]; then echo "Missing $(basename "$f"); build with make setup-tests" >&2; exit 1; fi
done
logs=$(mktemp -d /tmp/bifrost-lazy-tag-test.XXXXXX)
trap 'rm -rf -- "$logs"' EXIT

# run NAME EXPECT_LATE(yes|no|any) FIXTURE [ENV...]. The count is of Lean's accesses, so quick start is off unless ENV sets it.
run() {
    local name=$1 expect=$2 fixture=$3; shift 3
    local rc=0 late
    env -u BIFROST_ROOT -u BIFROST_LAZY_TAG BIFROST_QUICK_START=0 "$@" timeout -s KILL 40 "$emu" --verbose "$fixture" > "$logs/$name.log" 2>&1 || rc=$?
    if ((rc != 0)) || ! grep -Eiq 'all pass|all .*passed' "$logs/$name.log"; then
        echo "FAIL: $name (exit $rc)"; tail -20 "$logs/$name.log"; exit 1
    fi
    late=$(sed -n 's/.*accesses with a late tag strip: \([0-9]*\).*/\1/p' "$logs/$name.log" | sort -n | tail -1)
    if [[ -z "$late" ]]; then echo "FAIL: $name: no late tag strip count in the -v report"; exit 1; fi
    if [[ "$expect" == yes ]] && ((late == 0)); then echo "FAIL: $name: no access was compiled with a late strip"; exit 1; fi
    if [[ "$expect" == no ]] && ((late != 0)); then echo "FAIL: $name: $late accesses were compiled with a late strip"; exit 1; fi
    echo "$name: passed, $late accesses with a late strip"
}

run guards-default no "$guards"
run guards-late yes "$guards" BIFROST_LAZY_TAG=1
run guards-late-no-bmi2 yes "$guards" BIFROST_LAZY_TAG=1 BIFROST_NO_BZHI=1
run guards-late-carry yes "$guards" BIFROST_LAZY_TAG=1 BIFROST_CARRY_AFTER=0
run prctl-late yes "$prctl" BIFROST_LAZY_TAG=1
run guards-late-quick any "$guards" BIFROST_LAZY_TAG=1 BIFROST_QUICK_START=1
run prctl-late-quick any "$prctl" BIFROST_LAZY_TAG=1 BIFROST_QUICK_START=1
echo "jit_lazy_tag: ALL PASS"
