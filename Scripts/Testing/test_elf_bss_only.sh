#!/usr/bin/env bash
# An empty file portion of PT_LOAD can have an aligned offset past EOF.
# Build real ELF files with the cross-linker rather than modifying headers.
set -euo pipefail
repo=$(cd "$(dirname "$0")/../.." && pwd)
emu=$(realpath "${BIFROST_EMU:-$repo/bifrost-emu}")
cc=${AARCH64_CC:-$repo/Tools/aarch64-linux-gnu-cross/bin/aarch64-none-linux-gnu-gcc}
if [[ ! -x $emu ]]; then
    echo "missing: $emu" >&2; exit 2
fi
if ! command -v "$cc" >/dev/null; then
    cc=aarch64-linux-gnu-gcc
    if ! command -v "$cc" >/dev/null; then
        echo "elf_bss_only: skipped; no AArch64 GCC"
        exit 77
    fi
fi
work=$(mktemp -d "${TMPDIR:-/tmp}/bifrost-elf-bss.XXXXXX")
trap 'rm -rf -- "$work"' EXIT
mkdir -p "$work/home"
cat > "$work/zero.S" <<'ASM'
.global _start
.text
_start:
    adrp x1, storage
    add x1, x1, :lo12:storage
    adrp x2, storage_end
    add x2, x2, :lo12:storage_end
1:
    ldr x3, [x1], #8
    cbnz x3, 2f
    cmp x1, x2
    b.ne 1b
    mov x3, #42
    str x3, [x2, #-8]
    ldr x0, [x2, #-8]
    b 3f
2:
    mov x0, #1
3:
    mov x8, #93
    svc #0
.bss
.balign 4096
storage:
    .skip 8192
storage_end:
ASM
# Keep the interpreter's pure BSS separate from any linker-generated data.
cat > "$work/interp.ld" <<'LD'
ENTRY(_start)
PHDRS {
    text PT_LOAD FILEHDR PHDRS FLAGS(5);
    bss PT_LOAD FLAGS(6);
}
SECTIONS {
    . = SIZEOF_HEADERS;
    .text : { *(.text) } :text
    . = ALIGN(4096);
    .bss (NOLOAD) : { *(.bss) } :bss
    /DISCARD/ : { *(.dynamic) *(.dynsym) *(.dynstr) *(.hash) *(.gnu.hash) }
}
LD
cat > "$work/main.S" <<ASM
.global _start
.text
_start:
    mov x0, #0
    mov x8, #93
    svc #0
.section .interp,"a"
.asciz "$work/interp.so"
ASM
"$cc" -nostdlib -static -no-pie -Wl,--build-id=none "$work/zero.S" -o "$work/static"
"$cc" -nostdlib -shared -Wl,--build-id=none,-T,"$work/interp.ld" "$work/zero.S" -o "$work/interp.so"
"$cc" -nostdlib -static -no-pie -Wl,--build-id=none "$work/main.S" -o "$work/main"
python3 -I - "$work/static" "$work/interp.so" <<'PY'
import struct
import sys
from pathlib import Path

for name in sys.argv[1:]:
    data = Path(name).read_bytes()
    phoff = struct.unpack_from("<Q", data, 32)[0]
    size, count = struct.unpack_from("<HH", data, 54)
    headers = [struct.unpack_from("<IIQQQQQQ", data, phoff + n * size) for n in range(count)]
    if not any(kind == 1 and offset > len(data) and filesz == 0 and memsz == 8192
               for kind, flags, offset, vaddr, paddr, filesz, memsz, align in headers):
        raise SystemExit(f"{name}: linker did not emit the expected pure BSS segment")
PY

check() {
    local want=$1 status=0
    shift
    env -i PATH="$PATH" HOME="$work/home" timeout -s KILL 10 "$@" >"$work/run.log" 2>&1 || status=$?
    if (( status != want )); then
        echo "FAIL: $* exited $status; expected $want" >&2
        cat "$work/run.log" >&2
        return 1
    fi
}
ulimit -c 0
for engine in jit interpreter; do
    flags=()
    [[ $engine == jit ]] || flags+=(--no-jit)
    check 42 "$emu" "${flags[@]}" "$work/static"
    check 42 "$emu" "${flags[@]}" --guest-ld "$work/main"
    # The legacy path maps the interpreter, then runs the executable itself.
    check 0 "$emu" "${flags[@]}" --native-ld "$work/main"
    echo "PASS static, guest interpreter, and legacy interpreter with $engine"
done
if command -v qemu-aarch64 >/dev/null; then
    check 42 qemu-aarch64 "$work/static"
    check 42 qemu-aarch64 "$work/main"
    echo "PASS QEMU reference"
fi
echo "elf_bss_only: ALL PASS"
