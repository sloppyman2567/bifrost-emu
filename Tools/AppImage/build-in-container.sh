#!/bin/sh
# Runs inside the Ubuntu 24.04 container that build-appimage.sh starts: builds what the AppImage carries against glibc
# 2.39, so it runs on Ubuntu 24.04, Debian 13, Fedora 40 and anything newer.
#   /src  the sources (git archive of HEAD), writable
#   /out  where the results go: bin/bifrost-emu, lib/bifrost/*.so*, java/, tools/{bin,lib}/, licenses/
# Arguments: the UID and GID that should own /out afterwards.
set -eu
OWNER=${1:?owner uid}; GROUP=${2:?owner gid}
export DEBIAN_FRONTEND=noninteractive
# The container runs as root: hand both trees back however this ends, or the next build cannot remove them.
trap 'chown -R "$OWNER:$GROUP" /src /out' EXIT

apt-get update -qq
apt-get install -y -qq --no-install-recommends \
    build-essential pkg-config python3 curl ca-certificates xz-utils file patchelf \
    libegl-dev libffi-dev libgl-dev libsdl2-dev libwayland-dev libx11-dev \
    cmake ninja-build libxkbcommon-dev wayland-protocols libwayland-bin libxext-dev libxcursor-dev libxi-dev \
    libxrandr-dev libxfixes-dev libdrm-dev libgbm-dev libudev-dev libxss-dev libxtst-dev libdecor-0-dev \
    libasound2-dev libpulse-dev libpipewire-0.3-dev libjack-dev libsndio-dev libaudio-dev libdbus-1-dev \
    libusb-1.0-0-dev libfribidi-dev libthai-dev liburing-dev \
    e2fsprogs binutils openjdk-21-jdk-headless libxcb-cursor0 >/dev/null

cd /src
# SDL3 first: the Makefile compiles the Android window backend (and its dlopen of libSDL3) only when pkg-config finds
# SDL3 at parse time, and the AppImage carries its own copy so no desktop has to have it.
python3 Tools/Fetch/fetch-sdl3.py >/out/build.log 2>&1 || { tail -40 /out/build.log; exit 1; }
# The emulator without the host video decoders: the LineageOS image decodes in the guest, and FFmpeg's libraries are
# named differently on every distribution.
make -j"$(nproc)" USE_SDL2=1 USE_THUNK_GL=1 USE_MEDIA=0 all >>/out/build.log 2>&1 || { tail -40 /out/build.log; exit 1; }

mkdir -p /out/bin /out/lib/bifrost /out/tools/bin /out/tools/lib /out/licenses
install -m 755 bifrost-emu /out/bin/
cp -a Tools/sdl3/lib/libSDL3.so* /out/lib/bifrost/
# SDL2 from its release, not Ubuntu's: Ubuntu's links ALSA, PulseAudio, libsamplerate, X11, Wayland and libdecor
# directly, so a desktop without one of them could not start the emulator. SDL's own build loads them when present.
# (The release is signed by Sam Lantinga, key 1528635D8053A57F77D1E08630A59377A7763BE6; the hash is of that file.)
SDL2_VERSION=2.32.10
SDL2_SHA256=5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165
curl -fsSL -o /tmp/sdl2.tar.gz "https://github.com/libsdl-org/SDL/releases/download/release-$SDL2_VERSION/SDL2-$SDL2_VERSION.tar.gz"
echo "$SDL2_SHA256  /tmp/sdl2.tar.gz" | sha256sum -c - >/dev/null
tar -x -C /tmp -f /tmp/sdl2.tar.gz
cmake -S "/tmp/SDL2-$SDL2_VERSION" -B /tmp/sdl2-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DSDL_SHARED=ON -DSDL_STATIC=OFF \
    -DSDL_TEST=OFF >>/out/build.log 2>&1
cmake --build /tmp/sdl2-build --parallel "$(nproc)" >>/out/build.log 2>&1
cp -L /tmp/sdl2-build/libSDL2-2.0.so.0 /out/lib/bifrost/
# libffi is linked too; carry it, and look for both beside the emulator first.
cp -L "$(ldconfig -p | awk '$1 == "libffi.so.8" && /x86-64/ {print $NF; exit}')" /out/lib/bifrost/libffi.so.8
patchelf --set-rpath '$ORIGIN/../lib/bifrost' /out/bin/bifrost-emu
# Nothing the emulator carries may need more than the C library: what it does not carry, every desktop has.
for library in /out/lib/bifrost/libSDL2-2.0.so.0 /out/lib/bifrost/libSDL3.so.0; do
    extra=$(objdump -p "$library" | awk '/NEEDED/ {print $2}' | grep -v -E '^(libc|libm|libdl|libpthread|librt)\.so' || true)
    [ -z "$extra" ] || { echo "error: $library links $extra" >&2; exit 1; }
done

# A Java runtime with only what apksigner needs (it checks an app's signature before the app is installed).
modules=$(jdeps --ignore-missing-deps --print-module-deps --multi-release 21 /work/apksigner.jar)
jlink --add-modules "$modules" --strip-debug --no-man-pages --no-header-files --compress=2 --output /out/java

# debugfs reads the Android image's ext4 partition; readelf lists the image's libraries. Each carries the libraries it
# needs beyond glibc.
cp /sbin/debugfs /usr/bin/readelf /out/tools/bin/
for tool in /out/tools/bin/*; do
    ldd "$tool" | awk '$3 ~ /^\// {print $3}' | while read -r library; do
        case "$(basename "$library")" in
            libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|ld-linux*) ;;
            *) cp -L -n "$library" /out/tools/lib/ ;;
        esac
    done
    patchelf --set-rpath '$ORIGIN/../lib' "$tool"
done

# Qt's X11 platform plugin (in the bundled PySide6) needs libxcb-cursor, which not every desktop installs.
mkdir -p /out/qt
cp -L /usr/lib/x86_64-linux-gnu/libxcb-cursor.so.0 /out/qt/

# Licenses of what this container contributes, as Ubuntu ships them.
for package in libffi8 e2fsprogs libext2fs2t64 libcom-err2 libss2 binutils openjdk-21-jre-headless \
               libxcb-cursor0; do
    [ -f "/usr/share/doc/$package/copyright" ] && cp "/usr/share/doc/$package/copyright" "/out/licenses/$package.copyright"
done
cp /out/java/legal/java.base/LICENSE /out/licenses/openjdk-LICENSE 2>/dev/null || true
cp Tools/sdl3/share/licenses/SDL3/LICENSE.txt /out/licenses/SDL3-LICENSE.txt 2>/dev/null || true
cp "/tmp/SDL2-$SDL2_VERSION/LICENSE.txt" /out/licenses/SDL2-LICENSE.txt
dpkg-query -W -f '${Package} ${Version}\n' libffi8 e2fsprogs binutils openjdk-21-jdk-headless \
    libxcb-cursor0 > /out/licenses/ubuntu-24.04-versions.txt

