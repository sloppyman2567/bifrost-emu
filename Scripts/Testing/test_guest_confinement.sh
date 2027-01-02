#!/usr/bin/env bash
# Run Tests/Unit/test_guest_confinement.c in a root as a Linux program and as an Android app, next to a file, two sockets and a process
# of the host that it must not reach; arguments go to the emulator (--no-jit). Afterwards they have to be as they were.
set -eu
EMU=${BIFROST_EMU:-./bifrost-emu}
TEST=Tests/Unit/test_guest_confinement.elf
[ -f "$TEST" ] || { echo "$TEST is missing; build it with make setup-tests"; exit 1; }
WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-confine.XXXXXX")
HOST=
trap '[ -z "$HOST" ] || kill "$HOST" 2>/dev/null || true; rm -rf "$WORK"' EXIT
mkdir -p "$WORK/root/folder" "$WORK/host"
printf inside > "$WORK/root/folder/file"
printf outside > "$WORK/host/file"
chmod 644 "$WORK/host/file"
cp "$TEST" "$WORK/root/test.elf"
NAME=bifrost-confine-$$
python3 - "$WORK/host/socket" "$NAME" <<'PY' &
import socket, sys, time
held = []
for name in (sys.argv[1], "\0" + sys.argv[2]):
    held.append(socket.socket(socket.AF_UNIX)); held[-1].bind(name); held[-1].listen(8)
open(sys.argv[1] + ".ready", "w").close()
time.sleep(60)
PY
HOST=$!
for _ in $(seq 100); do [ -e "$WORK/host/socket.ready" ] && break; sleep 0.05; done
rm "$WORK/host/socket.ready"
for MODE in linux app; do
    FLAGS=()
    [ "$MODE" = linux ] || FLAGS=(--android-runtime --android-app-id 10123)
    "$EMU" "$@" "${FLAGS[@]}" --rootfs "$WORK/root" /test.elf "$MODE" "$WORK/host/file" "$WORK/host/socket" "$NAME" "$HOST"
done
[ "$(cat "$WORK/host/file") $(stat -c %a:%h "$WORK/host/file")" = "outside 644:1" ] || { echo "FAIL the host's file changed"; exit 1; }
[ "$(ls "$WORK/host" | tr '\n' ' ')" = "file socket " ] || { echo "FAIL something was made beside it"; exit 1; }
kill -0 "$HOST" || { echo "FAIL the host's process is gone"; exit 1; }
