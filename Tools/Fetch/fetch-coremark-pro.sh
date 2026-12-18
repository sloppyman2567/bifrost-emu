#!/bin/bash
# Fetch and cross-build EEMBC CoreMark-Pro for Bifrost with the bundled musl toolchain.
# Source stays in the ignored build/coremark-pro/ directory. The build uses single-context
# mode so 128 KiB musl thread stacks do not overflow parser-125k's recursive XML free.
set -euo pipefail

root="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$root"

commit=4832cc67b0926c7a80a4b7ce0ce00f4640ea6bec
checksum=f687d3e964132056f00b9f67c0b7f91dd6ac6211239cf63c67b695df71d24e80
dest=build/coremark-pro
binaries=(
    cjpeg-rose7-preset.exe
    core.exe
    linear_alg-mid-100x100-sp.exe
    loops-all-mid-10k-sp.exe
    nnet_test.exe
    parser-125k.exe
    radix2-big-64k.exe
    sha-test.exe
    zip-test.exe
)

complete() {
    [[ "$(cat "$dest/COMMIT" 2>/dev/null || true)" == "$commit" ]] || return 1
    local binary
    for binary in "${binaries[@]}"; do
        [[ -x "$dest/bin/$binary" ]] || return 1
    done
}

if complete; then
    echo "CoreMark-Pro $commit already built at $dest/bin/"
    exit 0
fi

toolchain=Tools/aarch64-linux-musl-cross
if [[ ! -x "$toolchain/bin/aarch64-linux-musl-gcc" ]]; then
    echo "Fetching the musl cross toolchain ..."
    ./Tools/Fetch/fetch-musl-toolchain.sh
fi

stage=$(mktemp -d build/.coremark-pro-fetch.XXXXXX)
trap 'rm -rf -- "$stage"' EXIT
url="https://github.com/eembc/coremark-pro/archive/$commit.tar.gz"
if [[ -n "${COREMARK_PRO_TARBALL:-}" ]]; then
    echo "Using CoreMark-Pro archive $COREMARK_PRO_TARBALL ..."
    cp "$COREMARK_PRO_TARBALL" "$stage/coremark-pro.tar.gz"
else
    echo "Downloading CoreMark-Pro $commit ..."
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --connect-timeout 15 --max-time 180 --retry 2 -o "$stage/coremark-pro.tar.gz" "$url"
    elif command -v wget >/dev/null 2>&1; then
        timeout -k 5 180 wget --timeout=15 --tries=2 -O "$stage/coremark-pro.tar.gz" "$url"
    else
        echo "Error: need curl or wget to download CoreMark-Pro." >&2
        exit 1
    fi
fi
printf '%s  %s\n' "$checksum" "$stage/coremark-pro.tar.gz" | sha256sum -c -
mkdir -p "$stage/extract"
tar -xzf "$stage/coremark-pro.tar.gz" -C "$stage/extract" --strip-components=1
[[ -f "$stage/extract/LICENSE.md" && -f "$stage/extract/Makefile" ]] || {
    echo "Error: CoreMark-Pro archive is missing expected files." >&2
    exit 1
}

echo "Configuring the musl cross toolchain ..."
cat > "$stage/extract/util/make/musl64.mak" <<EOF
# Cross toolchain for aarch64-linux-musl with Bifrost's bundled toolchain.
TOOLS = $root/$toolchain
TPREF = aarch64-linux-musl-
CC = \$(TOOLS)/bin/\$(TPREF)gcc
OBJOUT = -o
COBJT = -c
CINCD = -I
CDEFN = -D
OEXT = .o
AS = \$(TOOLS)/bin/\$(TPREF)as
LD = \$(TOOLS)/bin/\$(TPREF)gcc
EXEOUT = -o
EXE = .exe
AR = \$(TOOLS)/bin/\$(TPREF)ar
LIBTYPE = .a
LIBOUT =
INCLUDE = \$(TOOLS)/include
COMPILER_FLAGS = -g -O2 \$(CDEFN)NDEBUG \$(CDEFN)HOST_EXAMPLE_CODE=1 -std=gnu99 -static
COMPILER_NOOPT = -O0 -g \$(CDEFN)NDEBUG \$(CDEFN)HOST_EXAMPLE_CODE=1 -static
COMPILER_DEBUG = -O0 -g \$(CDEFN)HOST_EXAMPLE_CODE=1 -DBMDEBUG=1 -DTHDEBUG=1 -static
PACK_OPTS =
ifdef DDB
 CFLAGS = \$(COMPILER_DEBUG) \$(COMPILER_DEFS) \$(PLATFORM_DEFS) \$(PACK_OPTS)
else
 ifdef DDN
  CFLAGS = \$(COMPILER_NOOPT) \$(COMPILER_DEFS) \$(PLATFORM_DEFS) \$(PACK_OPTS)
 else
  CFLAGS = \$(COMPILER_FLAGS) \$(COMPILER_DEFS) \$(PLATFORM_DEFS) \$(PACK_OPTS)
 endif
endif
ifdef DDT
 CFLAGS += -DTHDEBUG=1
endif
WARNING_OPTIONS = -Wall -Wno-long-long -fno-asm -fsigned-char
COMPILER_INCLUDES =
COMPILER_DEFINES += HAVE_SYS_STAT_H=1 GCC_INLINE_MACRO=1 NO_RESTRICT_QUALIFIER=1 USE_SINGLE_CONTEXT=1
COMPILER_DEFINES += EE_SIZEOF_LONG=8 EE_SIZEOF_PTR=8 EE_PTR_ALIGN=8
COMPILER_DEFS = \$(addprefix \$(CDEFN),\$(COMPILER_DEFINES))
PLATFORM_DEFS = \$(addprefix \$(CDEFN),\$(PLATFORM_DEFINES))
ASSEMBLER_FLAGS =
ASSEMBLER_INCLUDES =
LINKER_FLAGS += -static
LINKER_INCLUDES =
LINKER_LAST += -lm -lrt -lpthread
LIBRARY_FLAGS = scr
SIZE = \$(TOOLS)/bin/\$(TPREF)size
SIZE_FLAGS =
ALL_TARGETS = \$(EXTRA_TARGETS_S) mkdir targets run results \$(EXTRA_TARGETS_F)
ARFLAGS = \$(LIBRARY_FLAGS)
LIBRARY = \$(AR) \$(ARFLAGS)
LIBRARY_LAST =
EOF

echo "Building CoreMark-Pro for aarch64-linux-musl ..."
if ! make -C "$stage/extract" TARGET=linux64 TOOLCHAIN=musl64 build > "$stage/build.log" 2>&1; then
    tail -60 "$stage/build.log" >&2
    exit 1
fi
for binary in "${binaries[@]}"; do
    [[ -x "$stage/extract/builds/linux64/musl64/bin/$binary" ]] || {
        echo "Error: CoreMark-Pro build did not produce $binary." >&2
        exit 1
    }
done

rm -rf "$dest"
mkdir -p "$dest"
mv "$stage/extract" "$dest/src"
cp -a "$dest/src/builds/linux64/musl64/bin" "$dest/bin"
printf '%s\n' "$commit" > "$dest/COMMIT"
echo "Built CoreMark-Pro $commit at $dest/bin/"
echo "Validate one workload: ./bifrost-emu $dest/bin/core.exe -v1 -i1"
echo "License: $dest/src/LICENSE.md (not distributed with Bifrost)."
