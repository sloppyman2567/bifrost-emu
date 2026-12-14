# Run by android_bionic_time.py in a new temporary directory. Only for a
# trusted, provisioned AOSP arm64 tree. Never patch the source checkout.
set -euo pipefail
umask 077
kit=$(dirname "$(realpath "$0")")
top=$(realpath "$1")
test -f "$top/out/soong/build.aosp_arm64.ninja"
test "$(git -C "$top/bionic" rev-parse HEAD)" = 8d67ca893c1523eb926b9080dbe4e2ffd2a27ba1
test "$(sha256sum "$top/bionic/libc/tzcode/localtime.c" | cut -d' ' -f1)" = 94734ca974ae7205dccef40dfcface2c3520ae67c932fb3af7aec1fd47e35b92
mkdir tree tmp
export TMPDIR=$PWD/tmp
cd tree
for d in prebuilts external system frameworks build art hardware libnativehelper packages development tools; do
    if [ -d "$top/$d" ]; then ln -s "$top/$d" "$d"; fi
done
cp -a --reflink=auto "$top/bionic" .
test ! -L bionic && test ! -L bionic/libc/tzcode/localtime.c
o=out/soong/.intermediates/bionic/libc
mkdir -p "$o"/{libc.arm64.map,syscalls-arm64,generated_android_ids}/gen out/host/linux-x86/bin
cp -L "$top/out/host/linux-x86/bin/ndkstubgen" out/host/linux-x86/bin/
cp -L "$top/out/soong/api_levels.json" out/soong/
python3 -B bionic/tools/generate-version-script.py arm64 bionic/libc/libc.map.txt "$o/libc.arm64.map/gen/libc.arm64.map.txt"
python3 -B bionic/libc/tools/gensyscalls.py arm64 bionic/libc/SYSCALLS.TXT > "$o/syscalls-arm64/gen/syscalls-arm64.S"
python3 -B build/make/tools/fs_config/fs_config_generator.py aidarray system/core/libcutils/include/private/android_filesystem_config.h > "$o/generated_android_ids/gen/generated_android_ids.h"
python3 -B "$kit/slice_soong.py" "$top"
target="$o/libc/android_arm64_armv8-a_shared_apex10000/unstripped/libc.so"
export PATH=$PWD/prebuilts/build-tools/linux-x86/bin:/usr/bin:/bin
for arm in stock prefix; do
    if [ "$arm" = prefix ]; then
        patch --batch --fuzz=0 -p1 -d bionic < "$kit/Bionic-inverse-prefix.patch"
        test "$(sha256sum bionic/libc/tzcode/localtime.c | cut -d' ' -f1)" = 6e31537cb4bdeabe13e78b5f89f4aa93709cf3ac9717510cd9af14edcdecd5d4
    fi
    prebuilts/build-tools/linux-x86/bin/ninja -f sliced.ninja -j2 "$target" > "../$arm.log" 2>&1 || { tail -n15 "../$arm.log"; exit 1; }
    mkdir "../$arm"
    prebuilts/clang/host/linux-x86/clang-r536225/bin/llvm-strip --strip-debug "$target" -o "../$arm/libc.so"
    sha256sum "../$arm/libc.so"
done
