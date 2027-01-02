#!/usr/bin/env bash
# bifrost-emu --binfmt with the real kernel, in a user namespace with a binfmt_misc list of its own (Linux 6.7): the machine's list and
# /etc stay as they are. Exits 77 where the kernel or its settings don't allow that.
set -eu
cd "$(dirname "$0")/../.."
if [ "${1:-}" != inside ]; then
    unshare -Urm sh -c 'mount -t binfmt_misc none /proc/sys/fs/binfmt_misc' 2>/dev/null || { echo "SKIP: no binfmt_misc list of one's own here"; exit 77; }
    WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-binfmt.XXXXXX")
    trap 'rm -rf "$WORK"' EXIT
    BIFROST_BINFMT_SAVED="$WORK/etc/bifrost.conf" WORK="$WORK" unshare -Urm bash "$0" inside
    exit
fi
mount -t binfmt_misc none /proc/sys/fs/binfmt_misc
EMU=$(readlink -f "${BIFROST_EMU:-./bifrost-emu}")
LIST=/proc/sys/fs/binfmt_misc
# A program that ends with 7 and prints nothing: mov x0, #7; mov x8, #93; svc #0.
python3 - "$WORK/seven" <<'PY'
import struct, sys
code = struct.pack("<3I", 0xD28000E0, 0xD2800BA8, 0xD4000001)
head = struct.pack("<16sHHIQQQIHHHHHH", b"\x7fELF\x02\x01\x01", 2, 183, 1, 0x400078, 64, 0, 0, 64, 56, 1, 64, 0, 0)
load = struct.pack("<IIQQQQQQ", 1, 5, 0, 0x400000, 0x400000, 120 + len(code), 120 + len(code), 0x1000)
open(sys.argv[1], "wb").write(head + load + code)
PY
chmod +x "$WORK/seven"
fail() { echo "FAIL $*"; exit 1; }
status() { local r=0; "$@" >"$WORK/out" 2>&1 || r=$?; echo "$r"; }
[ "$(status "$WORK/seven")" = 126 ] || fail "the program starts before it is on"
[ "$("$EMU" --binfmt status)" = off ] || fail "status before"
"$EMU" --binfmt on >/dev/null || fail "on"
[ "$(status "$WORK/seven")" = 7 ] || fail "the program doesn't start: $(cat "$WORK/out")"
grep -qx "interpreter $EMU" $LIST/bifrost || fail "another emulator is named"
"$EMU" --binfmt on >/dev/null && [ "$(status "$WORK/seven")" = 7 ] || fail "on twice"
case $("$EMU" --binfmt status) in "on: ARM64 programs start with $EMU") ;; *) fail "status: $("$EMU" --binfmt status)" ;; esac
# The saved line is what the kernel took.
echo -1 > $LIST/bifrost
cat "$BIFROST_BINFMT_SAVED" > $LIST/register && [ "$(status "$WORK/seven")" = 7 ] || fail "the saved entry"
"$EMU" --binfmt off >/dev/null && [ "$(status "$WORK/seven")" = 126 ] && [ ! -e "$BIFROST_BINFMT_SAVED" ] || fail "off"
"$EMU" --binfmt off >/dev/null || fail "off twice"
# Another emulator keeps its entry, unless it is turned off.
sed "s/^:bifrost:/:other:/; s#$EMU#/bin/true#" > $LIST/register <<< ":bifrost:M::$(sed -n "s/^MAGIC='\(.*\)'/\1/p" Scripts/Setup/binfmt.sh):$(sed -n "s/^MASK='\(.*\)'/\1/p" Scripts/Setup/binfmt.sh):$EMU:"
[ "$(status "$EMU" --binfmt on)" = 1 ] && grep -q "other (/bin/true) already" "$WORK/out" && [ ! -e $LIST/bifrost ] || fail "it takes over another entry"
echo 0 > $LIST/other
"$EMU" --binfmt on >/dev/null && [ "$(status "$WORK/seven")" = 7 ] || fail "an entry that is off is in the way"
[ "$(status "$EMU" --binfmt maybe)" = 1 ] || fail "an unknown word"
echo "test_binfmt: ALL PASS"
