#!/usr/bin/env bash
# Threads writing a range that userfaultfd moves away and refills (Tests/Unit/test_userfaultfd_threads.c), as ART's CMC GC
# does. It needs the host's userfaultfd: without one (a container's seccomp filter) the software page checks work alone and
# an access can still slip between a check and a move, so the test is skipped.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=${BIFROST_EMU:-$repo/bifrost-emu}
if [[ "$emu" != /* ]]; then emu="$PWD/$emu"; fi
fixture=$repo/Tests/Unit/test_userfaultfd_threads.elf
if [[ ! -f "$fixture" ]]; then echo "Missing $(basename "$fixture"); build with make setup-tests" >&2; exit 1; fi
python3 - <<'PY' || { echo "SKIP: this host refuses userfaultfd"; exit 77; }
import ctypes, sys
sys.exit(ctypes.CDLL(None).syscall(323, 0o2000000 | 1) < 0)  # x86-64 userfaultfd(O_CLOEXEC | UFFD_USER_MODE_ONLY)
PY
log=$(mktemp /tmp/bifrost-userfaultfd-threads.XXXXXX)
trap 'rm -f -- "$log"' EXIT
if ! timeout -s KILL 40 "$emu" --verbose "$fixture" > "$log" 2>&1; then tail -20 "$log"; exit 1; fi
grep 'userfaultfd threads:' "$log"
unguarded=$(sed -n 's/.*unguarded accesses: \([0-9]*\).*/\1/p' "$log" | tail -1)
if ((${unguarded:-0} == 0)); then echo "FAIL: every access kept its check, though the host covers missing pages"; exit 1; fi
echo "userfaultfd_threads: ALL PASS"
