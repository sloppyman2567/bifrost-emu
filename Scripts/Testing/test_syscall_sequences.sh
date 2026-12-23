#!/usr/bin/env bash
# Random but repeatable sequences of system calls, answered by Linux and by Bifrost, must read the same: in the JIT, in the
# interpreter and inside a BIFROST_ROOT, where paths take other code. Tests/Unit/syscall_sequences.c is both programs.
#
#   test_syscall_sequences.sh                  the seeds of the test suite
#   test_syscall_sequences.sh FIRST LAST [STEPS]   other seeds, to look for new differences
set -euo pipefail
ulimit -c 0  # a crash here is a finding, not a core file of the whole guest window

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
[[ $EMU = /* ]] || EMU="$PWD/$EMU"  # the programs run in directories of their own
GUEST="$REPO_ROOT/Tests/Unit/syscall_sequences.elf"
FIRST=${1:-1} LAST=${2:-12} STEPS=${3:-300}
for need in "$EMU" "$GUEST"; do [[ -e "$need" ]] || { echo "missing: $need" >&2; exit 2; }; done

WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-syscall-sequences.XXXXXX")
trap 'chmod -R u+rwX "$WORK" 2>/dev/null; rm -rf -- "$WORK"' EXIT
"${CC:-gcc}" -O1 -w "$REPO_ROOT/Tests/Unit/syscall_sequences.c" -o "$WORK/native"

# One run in an empty directory, three levels down inside its own tree. The transcript ends with how the program ended.
run() { # mode area seed
    local tree="$WORK/$1-$2-$3" status=0
    local -a program=("$EMU" "$GUEST")
    mkdir -p "$tree/1/2/3"
    case $1 in
        linux) program=("$WORK/native") ;;
        interpreter) program=("$EMU" --no-jit "$GUEST") ;;
        rooted) cp "$GUEST" "$tree/guest.elf"; program=(env BIFROST_ROOT="$tree" "$EMU" /guest.elf) ;;
    esac
    (cd "$tree/1/2/3" && exec timeout -k 2 40 "${program[@]}" "$2" "$3" "$STEPS") > "$WORK/$1-$2-$3.txt" 2> "$WORK/$1-$2-$3.err" || status=$?
    echo "exit $status" >> "$WORK/$1-$2-$3.txt"
    chmod -R u+rwX "$tree"
    rm -rf -- "$tree"
}
compare() { # area seed
    local mode
    run linux "$1" "$2"
    for mode in jit interpreter rooted; do
        run "$mode" "$1" "$2"
        cmp -s "$WORK/linux-$1-$2.txt" "$WORK/$mode-$1-$2.txt" || echo "$mode $1 $2" >> "$WORK/different"
    done
}
export -f run compare
export WORK EMU GUEST STEPS
: > "$WORK/different"
for area in files memory events signals; do
    for ((seed = FIRST; seed <= LAST; seed++)); do echo "$area $seed"; done
done | xargs -P "$(nproc)" -L 1 bash -c 'compare "$@" 2>/dev/null' _

count=$(wc -l < "$WORK/different")
sort "$WORK/different" | head -5 | while read -r mode area seed; do
    line=$(cmp "$WORK/linux-$area-$seed.txt" "$WORK/$mode-$area-$seed.txt" 2>&1 | grep -o '[0-9]*$' || true)
    line=${line:-$(wc -l < "$WORK/$mode-$area-$seed.txt")}
    echo "FAIL $mode: syscall_sequences $area $seed $STEPS, line $line"
    echo "  call:    $(head -n "$line" "$WORK/linux-$area-$seed.txt" | grep '^[0-9]' | tail -1)"
    echo "  Linux:   $(sed -n "${line}p" "$WORK/linux-$area-$seed.txt")"
    echo "  Bifrost: $(sed -n "${line}p" "$WORK/$mode-$area-$seed.txt") $(tail -n 1 "$WORK/$mode-$area-$seed.err" | cut -c1-200)"
done
[[ $count = 0 ]] || { echo "syscall_sequences: $count of $(((LAST - FIRST + 1) * 12)) runs differ from Linux"; exit 1; }
echo "syscall_sequences: ALL PASS ($(((LAST - FIRST + 1) * 12)) runs of $STEPS steps)"
