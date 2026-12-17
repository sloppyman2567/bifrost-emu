"""Extract the matching Android 15 arm64 libc rules from an existing Soong build."""
import mmap
from pathlib import Path
import re
import sys

EXTERNAL = {b"libarm-optimized-routines-string", b"libscudo", b"gwp_asan", b"llvmlibc", b"libpropertyinfoparser"}
HEADER = b"out/soong/.intermediates/bionic/libc/generated_android_ids/gen/generated_android_ids.h"


def write_modules(source, out):
    marker = b"# Module:  "
    start = source.find(marker)
    while start >= 0:
        end = source.find(b"\n\n", start)
        if end < 0:
            raise ValueError("Unsupported Soong module header")
        header = source[start:end]
        info = header.splitlines()
        name, variant = info[0].split()[-1], info[1].split()[-1]
        next_module = source.find(marker, end)
        if variant.startswith(b"android_arm64_armv8-a") and (b"# Defined: bionic/" in header or name in EXTERNAL):
            out.write(source[start:next_module if next_module >= 0 else len(source)])
        start = next_module


def slice_graph(soong, out):
    main = soong / "build.aosp_arm64.ninja"
    with main.open("rb") as stream:
        for line in stream:
            if line.startswith(b"build "):
                break
            out.write(line)
    for number in range(10):
        shard = soong / f"build.aosp_arm64.{number}.ninja"
        with shard.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as source:
            write_modules(source, out)
    # Exactly one order-only node supplies the generated Android IDs.
    with main.open("rb") as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as source:
        matches = re.findall(rb"build (dedup-[0-9a-f]+): phony \$\s+" + re.escape(HEADER) + b"\n", source)
        if len(matches) != 1:
            raise ValueError("Unsupported Soong graph: expected one generated Android IDs node")
        out.write(b"\nbuild " + matches[0] + b": phony " + HEADER + b"\n")


if __name__ == "__main__":
    with Path("sliced.ninja").open("wb") as output:
        slice_graph(Path(sys.argv[1]) / "out/soong", output)
