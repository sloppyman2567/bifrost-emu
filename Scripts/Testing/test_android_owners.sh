#!/usr/bin/env bash
# Run Tests/Unit/test_android_owners.c as an Android app, in a root laid out as Asgard lays one out; more arguments go to the
# emulator (--no-jit). Afterwards nothing the app was refused may be on the host.
set -eu
EMU=${BIFROST_EMU:-./bifrost-emu}
TEST=Tests/Unit/test_android_owners.elf
[ -f "$TEST" ] || { echo "$TEST is missing; build it with make setup-tests"; exit 1; }
ROOT=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-owners-test.XXXXXX")
trap 'rm -rf "$ROOT"' EXIT
umask 022
mkdir -p "$ROOT"/data/{user/0/{own/files,other},user_de/0/own,app/own-1,local/tmp,misc/profiles/cur,system} \
    "$ROOT"/system/lib "$ROOT"/storage/emulated/0
ln -s user/0 "$ROOT/data/data"
ln -s .. "$ROOT/data/user/0/own/link"
printf apk > "$ROOT/data/app/own-1/base.apk"   # writable on the host: only the emulator protects it
cp "$TEST" "$ROOT/test.elf"
BIFROST_ROOT_READONLY=/system:/data/app "$EMU" "$@" --android-runtime --android-app-id 10123 --rootfs "$ROOT" /test.elf
if find "$ROOT" -name made | grep -q .; then echo "FAIL a refused file was made"; exit 1; fi
[ -d "$ROOT/data/user/0/other" ] || { echo "FAIL another app's folder is gone"; exit 1; }
[ "$(cat "$ROOT/data/app/own-1/base.apk") $(stat -c %a:%h "$ROOT/data/app/own-1/base.apk")" = "apk 644:1" ] || { echo "FAIL the package changed"; exit 1; }
[ "$(stat -c %a "$ROOT/data/user/0")" = 755 ] || { echo "FAIL the shared folder's mode changed"; exit 1; }
