#!/usr/bin/env bash
# Compare seek and scalar positional I/O on inherited files, pipes and a real PTY.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=$(realpath "${BIFROST_EMU:-$repo/bifrost-emu}")
work=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-stdio-offsets.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
make -C "$repo" cross SRC=Tests/Unit/test_stdio_offsets.c OUT="$work/probe" >"$work/build.log" 2>&1 || {
    cat "$work/build.log" >&2; exit 1;
}
cd "$work"
unset BIFROST_ROOT
for engine in jit interpreter; do
    set --; [[ "$engine" == jit ]] || set -- --no-jit
    run() { timeout 10 "$emu" "$@"; }
    printf 'abcd' > input
    printf '0123' > output
    run "$@" ./probe file < input 1<> output 2> error || { cat error >&2; exit 1; }
    [[ $(cat output) == 'X1!3' ]]
    [[ $(printf 'abcd' | run "$@" ./probe pipe) == X ]]
    # A shell's stdout is often another nonseekable stream; use a genuine terminal as the separate control.
    python3 - "$emu" "$@" <<'PY'
import errno, os, pty, subprocess, sys
master, slave = pty.openpty()
try:
    os.write(master, b"z\n")
    with subprocess.Popen(sys.argv[1:] + ["./probe", "pty"], stdin=slave, stdout=slave, stderr=subprocess.PIPE) as process:
        os.close(slave)
        slave = -1
        try:
            _, error = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            raise
        if process.returncode:
            raise SystemExit(error.decode())
    output = b""
    while True:
        try:
            chunk = os.read(master, 4096)
        except OSError as error:
            if error.errno != errno.EIO:
                raise
            break
        if not chunk:
            break
        output += chunk
    if not output.endswith(b"X"):
        raise SystemExit(f"expected normal PTY output, got {output!r}")
finally:
    if slave >= 0:
        os.close(slave)
    os.close(master)
PY
    # grep reads ahead, then seeks back to leave the next line for another shell command.
    printf 'before\nmatch\nnext\nmatch\n' > input
    {
        [[ $(run "$@" "$repo/Tests/Apps/toybox" grep -m 1 match) == match ]]
        IFS= read -r next && [[ "$next" == next ]]
    } < input
    printf 'PASS %s file offsets, pipes, PTY and Toybox grep\n' "$engine"
done
echo 'stdio_offsets: ALL PASS'
