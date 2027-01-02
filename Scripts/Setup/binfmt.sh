#!/usr/bin/env bash
# Lets Linux start ARM64 programs with bifrost-emu by itself (binfmt_misc): `./program` instead of `bifrost-emu ./program`.
#
#   bifrost-emu --binfmt on|off|status      (or Scripts/Setup/binfmt.sh ACTION [EMULATOR])
#
# "on" writes one entry to the kernel and the same line to /etc/binfmt.d, which systemd reads at each start. Both need root: the
# script asks for it with sudo, or with a window where there is no terminal. Another emulator's entry for ARM64 is never touched.
set -eu
NAME=bifrost
ENTRIES=${BIFROST_BINFMT_ENTRIES:-/proc/sys/fs/binfmt_misc}   # the two can be replaced for the test
SAVED=${BIFROST_BINFMT_SAVED:-/etc/binfmt.d/$NAME.conf}
# The header of a 64-bit little-endian ARM64 program, as in QEMU's scripts/qemu-binfmt-conf.sh: an ordinary or a position-independent
# one (e_type 2 or 3, the mask's fe), whatever its OS/ABI byte says (the mask's 00).
MAGIC='\x7fELF\x02\x01\x01\x00\x00\x00\x00\x00\x00\x00\x00\x00\x02\x00\xb7\x00'
MASK='\xff\xff\xff\xff\xff\xff\xff\x00\xff\xff\xff\xff\xff\xff\xff\xff\xfe\xff\xff\xff'

die() { echo "bifrost-emu --binfmt: $*" >&2; exit 1; }
as_root() {
    if [ "$(id -u)" = 0 ]; then "$@"
    elif [ -t 0 ] && command -v sudo >/dev/null; then sudo -- "$@"
    elif command -v pkexec >/dev/null; then pkexec "$@"
    else die "this needs root; run it again with sudo"
    fi
}
field() { sed -n "s/^$2 //p" "$1" 2>/dev/null; }
# The name of another enabled entry that takes ARM64 programs.
other_entry() {
    local file
    for file in "$ENTRIES"/*; do
        case ${file##*/} in register|status|"$NAME") continue ;; esac
        [ "$(head -n 1 "$file" 2>/dev/null)" = enabled ] || continue
        case $(field "$file" magic) in 7f454c460201????????????????????????b700*) echo "${file##*/}"; return 0 ;; esac
    done
    return 1
}

ACTION=${1:-status}
EMULATOR=${2:-$(command -v bifrost-emu || true)}
case $ACTION in
on)
    [ -n "$EMULATOR" ] && [ -x "$EMULATOR" ] || die "bifrost-emu was not found"
    EMULATOR=$(readlink -f -- "$EMULATOR")
    case $EMULATOR in *[:\\]*|*[[:space:]]*) die "$EMULATOR: the kernel can't take a path with spaces, colons or backslashes" ;; esac
    [ ${#EMULATOR} -lt 128 ] || die "$EMULATOR: the path is too long for the kernel"
    [ -e "$ENTRIES/register" ] || as_root modprobe binfmt_misc 2>/dev/null || true
    [ -e "$ENTRIES/register" ] || die "$ENTRIES is not there; on systemd, start proc-sys-fs-binfmt_misc.automount"
    if OTHER=$(other_entry); then
        die "$OTHER ($(field "$ENTRIES/$OTHER" interpreter)) already starts ARM64 programs. Turn it off first: echo 0 | sudo tee $ENTRIES/$OTHER"
    fi
    LINE=":$NAME:M::$MAGIC:$MASK:$EMULATOR:"
    # The kernel takes an entry in one write, and doesn't replace one of the same name.
    # shellcheck disable=SC2016
    as_root sh -c '[ ! -e "$1/$2" ] || echo -1 > "$1/$2"; printf "%s" "$3" > "$1/register" && mkdir -p "$(dirname "$4")" && printf "%s\n" "$3" > "$4"' \
        sh "$ENTRIES" "$NAME" "$LINE" "$SAVED" || die "nothing was changed"
    echo "ARM64 programs now start with $EMULATOR. Turn it off with: bifrost-emu --binfmt off"
    ;;
off)
    if [ ! -e "$ENTRIES/$NAME" ] && [ ! -e "$SAVED" ]; then echo "It is already off."; exit 0; fi
    # shellcheck disable=SC2016
    as_root sh -c '[ ! -e "$1/$2" ] || echo -1 > "$1/$2"; rm -f "$3"' sh "$ENTRIES" "$NAME" "$SAVED" || die "nothing was changed"
    echo "ARM64 programs no longer start by themselves. bifrost-emu ./program works as before."
    ;;
status)
    if [ -e "$ENTRIES/$NAME" ]; then
        INTERPRETER=$(field "$ENTRIES/$NAME" interpreter)
        echo "on: ARM64 programs start with $INTERPRETER"
        [ -x "$INTERPRETER" ] || { echo "but it is not there any more; run bifrost-emu --binfmt on again, or off"; exit 1; }
        [ -e "$SAVED" ] || echo "until the next restart ($SAVED is missing)"
    elif OTHER=$(other_entry); then echo "off: $OTHER ($(field "$ENTRIES/$OTHER" interpreter)) starts ARM64 programs"
    else echo "off"
    fi
    ;;
*) die "say on, off or status" ;;
esac
