#!/usr/bin/env bash
# `bifrost-emu --setup-rootfs`: installs a rootfs the emulator then finds by itself, uninstalls it,
# and reports (status 127) when the executable has no checkout's installer beside it. Builds from the
# toolchains already in Tools/ (--no-fetch), so it never downloads.
set -euo pipefail

REPO_ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
EMU=${BIFROST_EMU:-"$REPO_ROOT/bifrost-emu"}
[[ -e "$EMU" ]] || { echo "missing: $EMU" >&2; exit 2; }
[[ -d "$REPO_ROOT/Tools/aarch64-linux-gnu-cross" && -d "$REPO_ROOT/Tools/aarch64-linux-musl-cross" ]] ||
    { echo "SKIP toolchains missing from Tools/ (run Scripts/Setup/install-rootfs.sh --toolchain-runtime once)"; exit 0; }

WORK=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-setup-rootfs.XXXXXX")
trap 'rm -rf -- "$WORK"' EXIT
fail=0
check() { # name, expected, actual
    if [[ "$2" == "$3" ]]; then echo "PASS $1"; else echo "FAIL $1 (expected '$2', got '$3')"; fail=1; fi
}
DEST="$WORK/prefix/share/bifrost/rootfs"

"$EMU" --setup-rootfs --toolchain-runtime --prefix "$WORK/prefix" --no-fetch >"$WORK/install.log" 2>&1 && rc=0 || rc=$?
check "install exits 0" 0 "$rc"
check "the rootfs has a glibc loader" yes "$([[ -e $DEST/lib/ld-linux-aarch64.so.1 ]] && echo yes || echo no)"

# A copy of the emulator in <prefix>/bin finds <prefix>/share/bifrost/rootfs without flags.
mkdir -p "$WORK/prefix/bin" && cp "$EMU" "$WORK/prefix/bin/"
out=$(env HOME="$WORK/home" XDG_DATA_HOME="$WORK/xdg" "$WORK/prefix/bin/bifrost-emu" "$REPO_ROOT/Tests/Apps/test_dyn_main_locks.elf" 2>&1 || true)
check "a dynamic program runs from the installed rootfs" yes "$([[ $out == *"ALL PASS"* ]] && echo yes || echo no)"

cp -a "$DEST" "$WORK/base"   # for the programs below
"$EMU" --setup-rootfs --prefix "$WORK/prefix" --uninstall >/dev/null 2>&1 && rc=0 || rc=$?
check "uninstall exits 0" 0 "$rc"
check "uninstall removes the rootfs" no "$([[ -e $DEST ]] && echo yes || echo no)"

mkdir "$WORK/solo" && cp "$EMU" "$WORK/solo/"
"$WORK/solo/bifrost-emu" --setup-rootfs >/dev/null 2>&1 && rc=0 || rc=$?
check "without an installer beside it the status is 127" 127 "$rc"

# A program whose library is missing: bifrost-emu names every missing one, also those of a library it does find, and --for
# passes them to the installer.
CC="$REPO_ROOT/Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc"
mkdir "$WORK/app" "$WORK/app/lib"
echo 'int far(void) { return 1; }' >"$WORK/far.c"
echo 'int far(void); int near(void) { return far(); }' >"$WORK/near.c"
echo 'int gone(void) { return 2; }' >"$WORK/gone.c"
echo 'int near(void); int gone(void); int SDL_Init(unsigned); int main(int c, char** v) { return c > 9 ? SDL_Init(0) : near() + gone() - 3; }' >"$WORK/main.c"
"$CC" -shared -fPIC -Wl,-soname,libfar.so.1 -o "$WORK/libfar.so.1" "$WORK/far.c"
"$CC" -shared -fPIC -Wl,-soname,libgone.so.2 -o "$WORK/libgone.so.2" "$WORK/gone.c"
"$CC" -shared -fPIC -Wl,-soname,libnear.so.1 -o "$WORK/app/lib/libnear.so.1" "$WORK/near.c" "$WORK/libfar.so.1"
echo 'int SDL_Init(unsigned f) { return 0; }' >"$WORK/sdl.c"
"$CC" -shared -fPIC -Wl,-soname,libSDL2-2.0.so.0 -o "$WORK/libSDL2-2.0.so.0" "$WORK/sdl.c"
"$CC" -o "$WORK/app/game" "$WORK/main.c" "$WORK/app/lib/libnear.so.1" "$WORK/libgone.so.2" "$WORK/libSDL2-2.0.so.0" \
    -Wl,--allow-shlib-undefined '-Wl,-rpath,$ORIGIN/lib'

# An installed package keeps the scripts in <prefix>/share/bifrost/setup (read-only); --setup-rootfs runs a copy
# from the user's cache, passes the options on and returns the script's status.
PKG="$WORK/pkg"
mkdir -p "$PKG/bin" "$PKG/share/bifrost/setup/Scripts/Setup" && cp "$EMU" "$PKG/bin/"
cat >"$PKG/share/bifrost/setup/Scripts/Setup/install-rootfs.sh" <<'STUB'
#!/usr/bin/env bash
echo "stub ran in $(cd "$(dirname "$0")/../.." && pwd) with: $*"
exit 7
STUB
chmod 555 "$PKG/share/bifrost/setup/Scripts/Setup/install-rootfs.sh"
out=$(env XDG_CACHE_HOME="$WORK/cache" "$PKG/bin/bifrost-emu" --setup-rootfs --profile demo --no-fetch 2>&1) && rc=0 || rc=$?
check "a packaged installer's status is returned" 7 "$rc"
check "it runs from the per-user cache, not the read-only package" yes "$([[ $out == *"stub ran in $WORK/cache/bifrost/setup with: --profile demo --no-fetch"* ]] && echo yes || echo no)"

mkdir -p "$PKG/share/bifrost/rootfs.d" && ln -s "$WORK/base" "$PKG/share/bifrost/rootfs.d/demo"
run_app() { env -u BIFROST_ROOT -u BIFROST_ROOTFS_PROFILE -u LD_LIBRARY_PATH HOME="$WORK/home" XDG_CONFIG_HOME="$WORK/cfg" XDG_DATA_HOME="$WORK/xdg" \
    XDG_CACHE_HOME="$WORK/cache" "$PKG/bin/bifrost-emu" "$@" 2>&1; }
out=$(run_app --rootfs-profile demo "$WORK/app/game") && rc=0 || rc=$?
check "a missing library ends the program with 127" 127 "$rc"
sdl=$'\n  libSDL2-2.0.so.0'; [[ $out == *"$sdl"* ]] || sdl=   # a build without SDL2 has no stand-in for it
check "every missing library is named, with the command" yes \
    "$([[ $out == *"are missing:"$'\n'"  libgone.so.2$sdl"$'\n'"  libfar.so.1"$'\n'*"--setup-rootfs --profile demo --for $WORK/app/game" ]] && echo yes || echo no)"
out=$(run_app --setup-rootfs --profile demo --for "$WORK/app/game") && rc=0 || rc=$?
check "--for hands them to the installer" yes \
    "$([[ $rc == 7 && $out == *"with: --into $PKG/bin/../share/bifrost/rootfs.d/demo --library libgone.so.2 "*"--library libfar.so.1" ]] && echo yes || echo no)"
sed -i 's/^exit 7$/exit 0/' "$PKG/share/bifrost/setup/Scripts/Setup/install-rootfs.sh"   # says it worked, adds nothing
out=$(run_app --setup-rootfs --profile demo --for "$WORK/app/game") && rc=0 || rc=$?
check "--for looks again and lists what is still missing" yes \
    "$([[ $rc == 1 && $out == *"Still missing:"$'\n'"  libgone.so.2"* && $out != *"Try starting"* ]] && echo yes || echo no)"
out=$(LD_LIBRARY_PATH="$WORK" "$PKG/bin/bifrost-emu" --rootfs-profile demo "$WORK/app/game" 2>&1) && rc=0 || rc=$?
check "with the libraries there it runs" 0 "$rc"
out=$(run_app --setup-rootfs --for "$WORK/main.c") && rc=0 || rc=$?
check "--for refuses what is not a program" 2 "$rc"

exit $fail
