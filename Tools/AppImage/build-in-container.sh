#!/bin/sh
# Builds what the AppImage carries, in Ubuntu 24.04: in the container build-appimage.sh starts, or in an Ubuntu 24.04
# distrobox (APPIMAGE_DISTROBOX). Ubuntu 24.04 has glibc 2.39, but what it builds needs only 2.38 (build-appimage.sh
# checks every file), so it runs on Fedora 39, Ubuntu 24.04, Debian 13 and anything newer.
#   SRC    the sources (git archive of HEAD), writable (default /src)
#   OUT    where the results go: bin/bifrost-emu, lib/bifrost/*.so*, java/, tools/{bin,lib}/, licenses/ (default /out)
#   INPUT  holds apksigner.jar (default /work)
# As root (the container) it installs the packages below and hands SRC and OUT to the UID and GID given as arguments;
# as a user (a distrobox) the packages must already be installed, and it prints the command for any that are missing.
set -eu
SRC=${SRC:-/src}; OUT=${OUT:-/out}; INPUT=${INPUT:-/work}
export DEBIAN_FRONTEND=noninteractive
. /etc/os-release
[ "$ID" = ubuntu ] && [ "$VERSION_ID" = 24.04 ] ||
    { echo "error: the AppImage is built in Ubuntu 24.04, not $PRETTY_NAME" >&2; exit 1; }
PACKAGES="build-essential pkg-config python3 git curl ca-certificates xz-utils file patchelf
    libegl-dev libffi-dev libgl-dev libsdl2-dev libwayland-dev libx11-dev
    cmake ninja-build libxkbcommon-dev wayland-protocols libwayland-bin libxext-dev libxcursor-dev libxi-dev
    libxrandr-dev libxfixes-dev libdrm-dev libgbm-dev libudev-dev libxss-dev libxtst-dev libdecor-0-dev
    libasound2-dev libpulse-dev libpipewire-0.3-dev libjack-dev libsndio-dev libaudio-dev libdbus-1-dev
    libusb-1.0-0-dev libfribidi-dev libthai-dev liburing-dev
    e2fsprogs binutils openjdk-21-jdk-headless libxcb-cursor0"
TMP=$(mktemp -d)
if [ "$(id -u)" = 0 ]; then
    OWNER=${1:?owner uid}; GROUP=${2:?owner gid}
    # The container runs as root: hand both trees back however this ends, or the next build cannot remove them.
    trap 'rm -rf "$TMP"; chown -R "$OWNER:$GROUP" "$SRC" "$OUT"' EXIT
    apt-get update -qq
    # shellcheck disable=SC2086
    apt-get install -y -qq --no-install-recommends $PACKAGES >/dev/null
else
    trap 'rm -rf "$TMP"' EXIT
    missing=$(for package in $PACKAGES; do
        dpkg-query -W -f '${Status}' "$package" 2>/dev/null | grep -q 'install ok installed' || echo "$package"
    done)
    [ -z "$missing" ] || { echo "error: install these first:" >&2
                           echo "  sudo apt-get install -y --no-install-recommends" $missing >&2; exit 1; }
fi

cd "$SRC"
# SDL3 first: the Makefile compiles the Android window backend (and its dlopen of libSDL3) only when pkg-config finds
# SDL3 at parse time, and the AppImage carries its own copy so no desktop has to have it.
python3 Tools/Fetch/fetch-sdl3.py >"$OUT"/build.log 2>&1 || { tail -40 "$OUT"/build.log; exit 1; }
# The emulator without the host video decoders: the LineageOS image decodes in the guest, and FFmpeg's libraries are
# named differently on every distribution.
make -j"$(nproc)" USE_SDL2=1 USE_THUNK_GL=1 USE_MEDIA=0 all >>"$OUT"/build.log 2>&1 || { tail -40 "$OUT"/build.log; exit 1; }

mkdir -p "$OUT"/bin "$OUT"/lib/bifrost "$OUT"/tools/bin "$OUT"/tools/lib "$OUT"/licenses "$OUT"/qt
# Copies a file of an Ubuntu package and notes the package, whose license and source are collected at the end.
carry() {  # FILE FOLDER
    cp -L "$1" "$2"/
    file=$(readlink -f "$1")
    package=$(dpkg -S "$file" 2>/dev/null || dpkg -S "${file#/usr}")   # some packages list their files without /usr
    echo "${package%%:*}" >>"$TMP"/packages
}
install -m 755 bifrost-emu "$OUT"/bin/
install -m 644 libbifrost-desktop.so "$OUT"/lib/bifrost/
cp -a Tools/sdl3/lib/libSDL3.so* "$OUT"/lib/bifrost/
# SDL2 from its release, not Ubuntu's: Ubuntu's links ALSA, PulseAudio, libsamplerate, X11, Wayland and libdecor
# directly, so a desktop without one of them could not start the emulator. SDL's own build loads them when present.
# (The release is signed by Sam Lantinga, key 1528635D8053A57F77D1E08630A59377A7763BE6; the hash is of that file.)
SDL2_VERSION=2.32.10
SDL2_SHA256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
curl -fsSL -o "$TMP"/sdl2.tar.gz "https://github.com/libsdl-org/SDL/releases/download/release-$SDL2_VERSION/SDL2-$SDL2_VERSION.tar.gz"
echo "$SDL2_SHA256  $TMP/sdl2.tar.gz" | sha256sum -c - >/dev/null
tar -x -C "$TMP" -f "$TMP"/sdl2.tar.gz
cmake -S "$TMP/SDL2-$SDL2_VERSION" -B "$TMP"/sdl2-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=ON -DSDL_STATIC=OFF \
    -DSDL_TEST=OFF >>"$OUT"/build.log 2>&1
cmake --build "$TMP"/sdl2-build --parallel "$(nproc)" >>"$OUT"/build.log 2>&1
cp -L "$TMP"/sdl2-build/libSDL2-2.0.so.0 "$OUT"/lib/bifrost/
# libffi is linked too; carry it, and look for both beside the emulator first.
carry "$(ldconfig -p | awk '$1 == "libffi.so.8" && /x86-64/ {print $NF; exit}')" "$OUT"/lib/bifrost
patchelf --set-rpath '$ORIGIN/../lib/bifrost' "$OUT"/bin/bifrost-emu
# The Makefile leaves out the Android window backend, which opens the bundled libSDL3 at run time, when pkg-config does
# not find SDL3; Android apps would then have no window. Its search path is only compiled in with the backend.
grep -q -a '/lib/bifrost/libSDL3.so.0' "$OUT"/bin/bifrost-emu ||
    { echo "error: the emulator was built without the SDL3 window backend (see $OUT/build.log)" >&2; exit 1; }
# Nothing the emulator carries may need more than the C library: what it does not carry, every desktop has.
for library in "$OUT"/lib/bifrost/libSDL2-2.0.so.0 "$OUT"/lib/bifrost/libSDL3.so.0; do
    extra=$(objdump -p "$library" | awk '/NEEDED/ {print $2}' | grep -v -E '^(libc|libm|libdl|libpthread|librt)\.so' || true)
    [ -z "$extra" ] || { echo "error: $library links $extra" >&2; exit 1; }
done

# A Java runtime with only what apksigner needs (it checks an app's signature before the app is installed).
modules=$(jdeps --ignore-missing-deps --print-module-deps --multi-release 21 "$INPUT"/apksigner.jar)
jlink --add-modules "$modules" --strip-debug --no-man-pages --no-header-files --compress=2 --output "$OUT"/java
echo openjdk-21-jre-headless >>"$TMP"/packages

# debugfs reads the Android image's ext4 partition; readelf lists the image's libraries. Each carries the libraries it
# needs beyond glibc.
carry /sbin/debugfs "$OUT"/tools/bin
carry /usr/bin/readelf "$OUT"/tools/bin
for tool in "$OUT"/tools/bin/*; do
    ldd "$tool" | awk '$3 ~ /^\// {print $3}' | while read -r library; do
        case "$(basename "$library")" in
            libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|ld-linux*) ;;
            *) carry "$library" "$OUT"/tools/lib ;;
        esac
    done
    patchelf --set-rpath '$ORIGIN/../lib' "$tool"
done

# Qt's X11 platform plugin (in the bundled PySide6) needs libxcb-cursor, which not every desktop installs.
carry /usr/lib/x86_64-linux-gnu/libxcb-cursor.so.0 "$OUT"/qt

# The license of every package something above came from and where its exact source is, then the license texts (GPL, LGPL
# and others) those files only point to.
sort -u "$TMP"/packages >"$TMP"/carried
while read -r package; do
    cp -L "/usr/share/doc/$package/copyright" "$OUT/licenses/$package.copyright"
    dpkg-query -W -f '${source:Package} ${source:Version}\n' "$package" >>"$TMP"/sources
done <"$TMP"/carried
sort -u "$TMP"/sources | while read -r name version; do
    echo "$name $version https://launchpad.net/ubuntu/+source/$name/$version"
done >"$OUT"/licenses/ubuntu-24.04-sources.txt
cp -rL /usr/share/common-licenses "$OUT"/licenses/common-licenses
cp "$OUT"/java/legal/java.base/LICENSE "$OUT"/licenses/openjdk-LICENSE
cp Tools/sdl3/share/licenses/SDL3/LICENSE.txt "$OUT"/licenses/SDL3-LICENSE.txt
cp "$TMP/SDL2-$SDL2_VERSION/LICENSE.txt" "$OUT"/licenses/SDL2-LICENSE.txt

