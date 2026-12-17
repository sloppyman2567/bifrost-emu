#!/usr/bin/env bash
# install-rootfs.sh must produce a rootfs that an installed bifrost-emu uses
# with no flags: PREFIX/bin/bifrost-emu finds PREFIX/share/bifrost/rootfs.
# Builds from the toolchains already in Tools/ (no downloads), into a
# temporary prefix.
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
cd "$REPO_ROOT"

EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
for need in "$EMU" Tests/Apps/hello_dyn_musl.elf Tests/Apps/hello_dyn_glibc.elf \
            Tools/aarch64-linux-gnu-cross Tools/aarch64-linux-musl-cross; do
    [[ -e "$need" ]] || { echo "missing: $need" >&2; exit 2; }
done

WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-rootfs-install.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
PREFIX="$WORK/prefix"
ROOTFS="$PREFIX/share/bifrost/rootfs"
# Use the real install target, not a hand-copied executable. Skip rebuilding
# the supplied binary (it may have been built with non-default options).
mkdir -p "$WORK/built"
cp "$EMU" "$WORK/built/bifrost-emu"
make -o "$WORK/built/bifrost-emu" install TARGET="$WORK/built/bifrost-emu" \
    DESTDIR="$WORK" PREFIX=/prefix >"$WORK/install.log"
fail=0
quiet() { "$@" >>"$WORK/commands.log" 2>&1; }
check() { if "$@"; then echo "PASS $CHECK_NAME"; else echo "FAIL $CHECK_NAME"; fail=1; fi; }
run_hello() {
    local out
    out=$(env -u BIFROST_ROOT -u LD_LIBRARY_PATH HOME="$WORK/home" XDG_DATA_HOME= \
          "$PREFIX/bin/bifrost-emu" "$1" 2>&1) && grep -q 'Hello, dynamic world' <<<"$out"
}

CHECK_NAME="install-rootfs builds a rootfs under PREFIX/share"
check quiet ./Scripts/Setup/install-rootfs.sh --toolchain-runtime --prefix "$PREFIX" --no-fetch
CHECK_NAME="installed rootfs has both loaders, ld.so.cache and /etc"
check test -e "$ROOTFS/lib/ld-linux-aarch64.so.1" -a -e "$ROOTFS/lib/ld-musl-aarch64.so.1" \
        -a -s "$ROOTFS/etc/ld.so.cache" -a -e "$ROOTFS/etc/passwd"
CHECK_NAME="no staging directories left behind"
check test -z "$(find "$PREFIX/share/bifrost" -maxdepth 1 -name '.rootfs-*')"
for libc in musl glibc; do
    CHECK_NAME="$libc program runs from the installed layout with no flags"
    check run_hello Tests/Apps/hello_dyn_$libc.elf
done

# The command printed by install.sh must work outside the checkout. Its cache
# is separate from the package, so an interrupted toolchain install there must
# not replace a working rootfs with one missing a loader.
setup() {
    env -u AARCH64_SYSROOT XDG_CACHE_HOME="$WORK/cache" \
        "$PREFIX/bin/bifrost-emu" --setup-rootfs --toolchain-runtime --prefix "$PREFIX" --no-fetch
}
tools="$WORK/cache/bifrost/setup/Tools"
mkdir -p "$tools/aarch64-linux-musl-cross"
ln -s "$REPO_ROOT/Tools/aarch64-linux-gnu-cross" "$tools/"
touch "$ROOTFS/keep"
CHECK_NAME="an incomplete build does not replace a working rootfs"
if setup >"$WORK/incomplete.log" 2>&1 || ! grep -q 'ld-musl-aarch64.so.1' "$WORK/incomplete.log" || [[ ! -e $ROOTFS/keep ]]; then
    echo "FAIL $CHECK_NAME"; fail=1
else echo "PASS $CHECK_NAME"; fi
rmdir "$tools/aarch64-linux-musl-cross"
ln -s "$REPO_ROOT/Tools/aarch64-linux-musl-cross" "$tools/"
CHECK_NAME="installed --setup-rootfs works after the toolchain is restored"
check quiet setup
CHECK_NAME="the installed command replaced the rootfs"
check test ! -e "$ROOTFS/keep"
for libc in musl glibc; do
    CHECK_NAME="$libc runs after --setup-rootfs"
    check run_hello Tests/Apps/hello_dyn_$libc.elf
done

# The new default must choose pinned archives even when SDKs are available.
# An offline miss must not fetch packages or replace the previous installation.
touch "$ROOTFS/keep-pinned-miss"
CHECK_NAME="default uses the pinned cache and leaves a working rootfs alone on an offline miss"
if env -u AARCH64_SYSROOT XDG_CACHE_HOME="$WORK/no-runtime-cache" \
        ./Scripts/Setup/install-rootfs.sh --prefix "$PREFIX" --no-fetch >"$WORK/pinned-miss.log" 2>&1 ||
        ! grep -q 'is missing or damaged' "$WORK/pinned-miss.log" || [[ ! -e $ROOTFS/keep-pinned-miss ]]; then
    cat "$WORK/pinned-miss.log"
    echo "FAIL $CHECK_NAME"; fail=1
else
    echo "PASS $CHECK_NAME"
fi

# Reinstalling replaces the previous rootfs and keeps working.
touch "$ROOTFS/stale-marker"
CHECK_NAME="reinstall replaces the old rootfs"
check quiet ./Scripts/Setup/install-rootfs.sh --toolchain-runtime --prefix "$PREFIX" --no-fetch
CHECK_NAME="reinstalled rootfs drops files from the old one"
check test ! -e "$ROOTFS/stale-marker"
CHECK_NAME="reinstalled rootfs still runs programs"
check run_hello Tests/Apps/hello_dyn_musl.elf

CHECK_NAME="uninstall refuses a directory that is not a rootfs"
mkdir -p "$WORK/other/share/bifrost/rootfs"; touch "$WORK/other/share/bifrost/rootfs/keep"
if ./Scripts/Setup/install-rootfs.sh --prefix "$WORK/other" --uninstall >/dev/null 2>&1 \
        || [[ ! -e "$WORK/other/share/bifrost/rootfs/keep" ]]; then echo "FAIL $CHECK_NAME"; fail=1
else echo "PASS $CHECK_NAME"; fi
CHECK_NAME="uninstall removes the installed rootfs"
check quiet ./Scripts/Setup/install-rootfs.sh --prefix "$PREFIX" --uninstall
CHECK_NAME="uninstalled rootfs is gone"
check test ! -e "$ROOTFS"

mkdir -p "$PREFIX/lib/bifrost"
touch "$PREFIX/lib/bifrost/libSDL3.so.backup" "$PREFIX/share/bifrost/keep"
touch "$PREFIX/share/bifrost/setup/Scripts/Setup/unrelated"
mkdir -p "$ROOTFS"
touch "$ROOTFS/keep"
make uninstall DESTDIR="$WORK" PREFIX=/prefix >>"$WORK/install.log" 2>&1
CHECK_NAME="uninstall removes setup scripts, not unrelated files"
check test ! -e "$PREFIX/share/bifrost/setup/Scripts/Setup/install-rootfs.sh" \
        -a -e "$PREFIX/share/bifrost/setup/Scripts/Setup/unrelated" -a -e "$PREFIX/share/bifrost/keep"
CHECK_NAME="uninstall leaves user data and unrelated SDL backups alone"
check test -e "$ROOTFS/keep" -a -e "$PREFIX/lib/bifrost/libSDL3.so.backup" -a ! -e "$PREFIX/bin/bifrost-emu"
rm "$PREFIX/share/bifrost/setup/Scripts/Setup/unrelated"
make uninstall DESTDIR="$WORK" PREFIX=/prefix >>"$WORK/install.log" 2>&1
CHECK_NAME="repeat uninstall removes the empty setup tree"
check test ! -e "$PREFIX/share/bifrost/setup"

exit $fail
