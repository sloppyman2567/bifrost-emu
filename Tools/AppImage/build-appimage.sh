#!/bin/sh
# Builds the installer AppImage: build/appimage/Bifrost-Installer-<version>-x86_64.AppImage.
#
#   Tools/AppImage/build-appimage.sh
#   APPIMAGE_DISTROBOX=NAME Tools/AppImage/build-appimage.sh   # build the native part in that Ubuntu 24.04 distrobox
#
# Needs docker (the emulator, SDL3, the Java runtime and the image tools are built in an Ubuntu 24.04 container) or an
# Ubuntu 24.04 distrobox with build-in-container.sh's packages installed; appimagetool, git, curl, objdump; and what
# `make android-provision` needs on this machine (the launcher and the Android adapters are built here; they run inside
# the guest, so the host's glibc does not matter). The build fails if any program or library it carries needs more than
# glibc 2.38 or GCC 13's libstdc++ (GLIBCXX 3.4.32).
# The emulator and Asgard come from HEAD: commit them first. The AppImage carries PySide6 (LGPLv3) for its windows, never PyQt6 (GPLv3).
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
WORK="$ROOT/build/appimage"
PYTHON_RELEASE=20261124
PYTHON_URL="https://github.com/astral-sh/python-build-standalone/releases/download/$PYTHON_RELEASE/cpython-3.12.16%2B$PYTHON_RELEASE-x86_64-unknown-linux-gnu-install_only.tar.gz"
PYTHON_SHA256=6774c7f49ee21c1723f7ac91961a5bf9f3ee3ae6e4d82ff58bd358958b546461
# The libraries linked into that Python. Its archive leaves their licenses out, so they come from the same release's sources.
PYTHON_LIBRARIES="bzip2 expat libedit libffi liblzma libuuid mpdecimal ncurses openssl-3 sqlite zlib"
PYTHON_LICENSES_SHA256=ca3551763a65f83d1a88df49d3087c7a962b5346704eb76db044552213a466eb
PYSIDE_VERSION=6.12.0
cd "$ROOT"

DISTROBOX=${APPIMAGE_DISTROBOX:-}
for tool in $([ -n "$DISTROBOX" ] && echo distrobox || echo docker) appimagetool git curl objdump; do
    command -v "$tool" >/dev/null || { echo "error: $tool is needed to build the AppImage" >&2; exit 1; }
done
# The emulator and the Asgard scripts come from HEAD (git archive); the launcher and the adapters are built here from
# the working tree, so their sources must match HEAD.
dirty=$(git status --porcelain -- Guest/Android Scripts/Android Tools/Android)
if [ -n "$dirty" ]; then
    echo "error: the launcher and adapters are built from the working tree, the rest from HEAD; commit or stash these:" >&2
    echo "$dirty" >&2
    exit 1
fi
version=$(sed -n 's/.*VERSION *= *"\([^"]*\)".*/\1/p' Include/Bifrost/Version.hpp | head -n 1)

echo "== Android parts built on this machine (each step keeps what is current)"
python3 Tools/Android/fetch-aapt2.py
python3 Tools/Android/fetch-android-package-tools.py
python3 Tools/Android/fetch-android-runtime.py
make android-runtime-adapters android-managed-launcher
# The two codec programs the framework step would compile with clang, which the AppImage does not carry: they come from
# this machine's framework (rebuilt here if the sources or the pinned image changed; that downloads the image once).
python3 Tools/Android/android_framework.py --replace-obsolete
python3 Tools/Android/android_codecs.py --save-prebuilt

echo "== The emulator, SDL3, Java and the image tools, in Ubuntu 24.04"
rm -rf "$WORK/src" "$WORK/container-out" "$WORK/AppDir"
mkdir -p "$WORK/src" "$WORK/container-out" "$WORK/work" "$WORK/cache"
git archive HEAD | tar -x -C "$WORK/src"
mkdir -p "$WORK/src/Tools/AppImage"
cp Tools/AppImage/build-in-container.sh "$WORK/src/Tools/AppImage/"   # this script's own companion, as checked out
cp Tools/android-tools/apksigner.jar "$WORK/work/"
if [ -n "$DISTROBOX" ]; then
    # The distrobox shares this home directory, so it builds in place, as this user.
    distrobox enter "$DISTROBOX" -- env SRC="$WORK/src" OUT="$WORK/container-out" INPUT="$WORK/work" \
        sh "$WORK/src/Tools/AppImage/build-in-container.sh"
else
    docker run --rm -v "$WORK/src:/src" -v "$WORK/container-out:/out" -v "$WORK/work:/work:ro" ubuntu:24.04 \
        sh /src/Tools/AppImage/build-in-container.sh "$(id -u)" "$(id -g)"
fi
out="$WORK/container-out"

echo "== Python $PYTHON_URL with PySide6 $PYSIDE_VERSION"
archive="$WORK/cache/python.tar.gz"
if [ ! -f "$archive" ] || [ "$(sha256sum "$archive" | cut -d' ' -f1)" != "$PYTHON_SHA256" ]; then
    curl -fL --retry 3 -o "$archive.part" "$PYTHON_URL"
    mv "$archive.part" "$archive"
fi
[ "$(sha256sum "$archive" | cut -d' ' -f1)" = "$PYTHON_SHA256" ] || { echo "error: $archive does not match its pin" >&2; exit 1; }
texts="$WORK/cache/python-licenses-$PYTHON_RELEASE"
mkdir -p "$texts"
for library in $PYTHON_LIBRARIES; do
    if [ ! -s "$texts/$library.txt" ]; then
        curl -fsSL --retry 3 -o "$texts/$library.part" \
            "https://raw.githubusercontent.com/astral-sh/python-build-standalone/$PYTHON_RELEASE/LICENSE.$library.txt"
        mv "$texts/$library.part" "$texts/$library.txt"
    fi
done
[ "$(for library in $PYTHON_LIBRARIES; do cat "$texts/$library.txt"; done | sha256sum | cut -d' ' -f1)" = "$PYTHON_LICENSES_SHA256" ] ||
    { echo "error: the license texts in $texts do not match their pin" >&2; exit 1; }
app="$WORK/AppDir"
mkdir -p "$app/runtime"
tar -x -C "$app/runtime" -f "$archive"   # -> runtime/python
python="$app/runtime/python/bin/python3"
"$python" -m pip install --quiet --no-cache-dir --only-binary :all: --disable-pip-version-check \
    "PySide6-Essentials==$PYSIDE_VERSION"
qtlib=$("$python" -c 'import PySide6, pathlib; print(pathlib.Path(PySide6.__file__).parent / "Qt/lib")')
cp "$out/qt/libxcb-cursor.so.0" "$qtlib/"
# What neither the installer nor the app library uses (_dbm is Berkeley DB, which has license terms of its own).
stdlib="$app/runtime/python/lib/python3.12"
rm -rf "$stdlib/test" "$stdlib/idlelib" "$stdlib/tkinter" "$stdlib/turtledemo" "$stdlib/lib2to3" \
       "$app/runtime/python/lib/"tcl* "$app/runtime/python/lib/"tk* "$app/runtime/python/lib/"libtcl* \
       "$app/runtime/python/lib/"libtk* "$app/runtime/python/lib/"itcl* "$app/runtime/python/lib/"thread* \
       "$stdlib/lib-dynload/_tkinter"* "$stdlib/lib-dynload/_dbm"*
find "$app/runtime/python" -name __pycache__ -type d -prune -exec rm -rf {} +
# pip's command scripts name the build folder in their first line, so they work nowhere else.
grep -lZ "^#!$app" "$app/runtime/python/bin/"* | xargs -0r rm -f

echo "== The payload"
mkdir -p "$app/payload/bin" "$app/payload/lib" "$app/payload/asgard/Scripts/Setup" "$app/payload/asgard/Tests/Unit" \
         "$app/payload/asgard/build" "$app/runtime/tools" "$app/licenses"
cp "$out/bin/bifrost-emu" "$app/payload/bin/"
# Ship the same allowlist as source and Debian installs, from the same commit as the executable.
# This only stages setup files. No Linux rootfs is bundled or installed by the AppImage.
make -C "$WORK/src" install-rootfs-setup install-linux-app ROOTFS_SETUP_DIR="$app/payload/linux-setup" \
    LINUX_APP_BIN_DIR="$app/payload/bin" USE_SDL2=0 USE_THUNK_GL=0
cp -a "$out/lib/bifrost" "$app/payload/lib/"
cp -a "$out/java" "$app/runtime/java"
cp -a "$out/tools/bin" "$out/tools/lib" "$app/runtime/tools/"
asgard="$app/payload/asgard"
for part in Scripts/Android Tools/Android Guest/Android; do
    mkdir -p "$asgard/$(dirname "$part")"
    cp -a "$WORK/src/$part" "$asgard/$part"
done
find "$asgard/Scripts/Android" \( -name 'test_*' -o -name 'run_*.sh' \) -delete
cp "$WORK/src/Scripts/Setup/install-asgard.py" "$asgard/Scripts/Setup/"
cp "$WORK/src/Tests/Unit/android_bionic_start.S" "$asgard/Tests/Unit/"
cp -a "$WORK/src/LICENSES" "$asgard/"
mkdir -p "$asgard/Tools"
cp -a Tools/android-tools Tools/android-runtime "$asgard/Tools/"
cp -a build/android-adapters build/android-managed-launcher build/android-codec-adapters "$asgard/build/"

# Even a stock-only update replaces the directory left by an interrupted install.
mkdir -p "$asgard/build/android-bionic-time"
if [ -e build/android-bionic-time ]; then
    python3 "$asgard/Tools/Android/android_bionic_time.py" --copy-from build/android-bionic-time
    cp "$asgard/build/android-bionic-time/NOTICE" "$app/licenses/Bionic-inverse-v1.txt"
fi

echo "== The installer, its icon and the licenses"
cp Tools/AppImage/AppRun Tools/AppImage/installer.py Tools/AppImage/bifrost-installer.desktop "$app/"
chmod 755 "$app/AppRun"
cp Assets/Branding/bifrost-emu-icon.svg "$app/"
ln -sf bifrost-emu-icon.svg "$app/.DirIcon"
echo "$version" > "$app/VERSION"
# What the installer compares with an existing install: the commit (and its date, which orders two builds) and stamps of
# the bundled runtime and of Asgard, which are copied again only when they changed.
runtime_stamp=$(cd "$app/runtime" && find . -type f -printf '%P %s\n' | LC_ALL=C sort | sha256sum | cut -c1-16)
asgard_stamp=$("$python" -B -c 'import sys; sys.path.insert(0, sys.argv[1]); import installer
print(installer.asgard_stamp(sys.argv[2]))' "$app" "$asgard")
printf '{"version": "%s", "revision": "%s", "committed": %s, "runtime": "%s", "asgard_stamp": "%s"}\n' "$version" \
    "$(git rev-parse --short=8 HEAD)" "$(git log -1 --format=%ct HEAD)" "$runtime_stamp" "$asgard_stamp" > "$app/BUILD.json"
cp -a "$out/licenses/." "$app/licenses/"
cp LICENSE "$app/licenses/bifrost-emu-0BSD.txt"
cp -a LICENSES "$app/licenses/bifrost-emu"
cp ThirdParty/zlib/LICENSE "$app/licenses/zlib-LICENSE.txt"
cp "$app/runtime/python/lib/python3.12/LICENSE.txt" "$app/licenses/python-LICENSE.txt"
for library in $PYTHON_LIBRARIES; do cp "$texts/$library.txt" "$app/licenses/python-$library-LICENSE.txt"; done
cat > "$app/licenses/README.txt" <<EOF
bifrost-emu $version

The installer copies this folder to share/bifrost/licenses, beside what it installs. bifrost-emu's own code is under the 0BSD license (bifrost-emu-0BSD.txt); parts of its Android layer are Apache-2.0
(bifrost-emu/). It comes with these programs and libraries, unchanged except that a few tools were told to look for their
libraries beside them. The full GPL and LGPL texts are in common-licenses/.
- Python 3.12 (python-build-standalone $PYTHON_RELEASE), PSF license, and the libraries inside it (python-*-LICENSE.txt):
  https://github.com/astral-sh/python-build-standalone
- PySide6 and Qt $PYSIDE_VERSION (PySide6-Essentials wheel), used under the LGPLv3 (common-licenses/LGPL-3 and GPL-3). Source:
  https://download.qt.io/official_releases/QtForPython/pyside6/PySide6-$PYSIDE_VERSION-src/ and
  https://download.qt.io/official_releases/qt/${PYSIDE_VERSION%.*}/$PYSIDE_VERSION/single/. The Qt libraries are separate files in
  runtime/python/lib/python3.12/site-packages/PySide6/Qt/lib, and you may replace them with your own build. The libraries inside
  Qt and their licenses are listed at https://doc.qt.io/qt-6/licenses-used-in-qt.html
- OpenJDK 21 (a jlink image of Ubuntu 24.04's openjdk-21), GPLv2 with the Classpath Exception; more in runtime/java/legal
- debugfs (e2fsprogs, GPLv2), readelf (binutils, GPLv3), and the libraries they, Qt and the emulator need, from Ubuntu 24.04:
  each package's license is in <package>.copyright, and ubuntu-24.04-sources.txt has the version and source of each
- SDL2 and SDL3 (zlib license), built from their releases: https://github.com/libsdl-org/SDL/releases
- the unpacking part of Android's zlib (zlib-LICENSE.txt), built into bifrost-emu with small changes:
  https://android.googlesource.com/platform/external/zlib/
- Android's build tools and libraries: asgard/Tools/android-tools/NOTICE and asgard/Tools/android-runtime/rootfs/NOTICE.html.gz
EOF

# Ubuntu's copyright files name the texts they rely on by path; Qt's wheel only names the LGPL.
missing=$({ printf '%s\n' GPL-2 GPL-3 LGPL-3
            grep -h -o '/usr/share/common-licenses/[A-Za-z0-9.+-]*' "$app"/licenses/*.copyright | sed 's|.*/||; s/\.$//'; } |
    sort -u | while read -r text; do [ -s "$app/licenses/common-licenses/$text" ] || echo "$text"; done)
[ -z "$missing" ] || { echo "error: the AppImage has no copy of these licenses:" $missing >&2; exit 1; }

echo "== Every program and library needs glibc 2.38 and GLIBCXX 3.4.32 at most"
# Ubuntu 24.04's headers and libstdc++ (GCC 14) can bring in newer symbol versions; a desktop with glibc 2.38 and GCC 13
# (Fedora 39) could not load such a file. The versions are the newest each file imports.
too_new=$(find "$app" -type f \( -name '*.so*' -o -perm -u+x \) -exec objdump -T {} + 2>/dev/null | awk '
    /^[^ ]*:[ \t]+file format/ { file = $1; sub(/:$/, "", file) }
    match($0, /GLIBC_2\.[0-9]+/) { split(substr($0, RSTART + 6, RLENGTH - 6), v, "."); if (v[2] > 38) bad[file ": " substr($0, RSTART, RLENGTH)] = 1 }
    match($0, /GLIBCXX_3\.4\.[0-9]+/) { split(substr($0, RSTART + 8, RLENGTH - 8), v, "."); if (v[3] > 32) bad[file ": " substr($0, RSTART, RLENGTH)] = 1 }
    END { for (entry in bad) print entry }' | sort)
[ -z "$too_new" ] || { echo "error: these need a newer glibc or libstdc++ than 2.38 / 3.4.32:" >&2; echo "$too_new" >&2; exit 1; }

echo "== appimagetool"
output="$WORK/Bifrost-Installer-$version-x86_64.AppImage"
# Written beside it and renamed over it: an AppImage someone is running cannot be overwritten in place.
ARCH=x86_64 appimagetool --no-appstream "$app" "$output.new"
mv -f "$output.new" "$output"
echo "Built $output ($(du -h "$output" | cut -f1))"
