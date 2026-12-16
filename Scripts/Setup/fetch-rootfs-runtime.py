#!/usr/bin/env python3
"""Download a pinned AArch64 runtime, not the SDKs used to develop Bifrost."""
import argparse
import hashlib
import io
import os
from pathlib import Path, PurePosixPath
import re
import sys
import tarfile
import tempfile
from urllib.request import urlopen

# Debian snapshot on 2026-12-16. SHA-256 and sizes are from the signed
# experimental (libc6 and iconv extras), forky (GCC), and trixie (musl) arm64 indices.
SNAPSHOT = "https://snapshot.debian.org/archive/debian/20261216T021639Z/"
PACKAGES = (
    ("pool/main/g/glibc/libc6_2.44-5_arm64.deb", 1489240,
     "ce619d5e22dafb785f5da47f14668f6395487e970f4feb5a7947f59285dd9993", "glibc"),
    ("pool/main/g/glibc/libc-gconv-modules-extra_2.44-5_arm64.deb", 1130844,
     "c60ba7aa2a71e00f3bbf72579a870395e33c74f4c9e1d4e59b9c1b20112ddfd1", "glibc"),
    ("pool/main/g/gcc-16/libgcc-s1_16.2.0-8_arm64.deb", 53256,
     "0030cdc4393d5c750825dae65f80b1d68aa498ddbc0dc98fc539eef876b517d5", "gcc"),
    ("pool/main/g/gcc-16/libstdc++6_16.2.0-8_arm64.deb", 701120,
     "0018079bc1cbfdb99a45185f4f5e9c3248c7ede7939d9543a41e5144d2ab6cf1", "gcc"),
    ("pool/main/g/gcc-16/libatomic1_16.2.0-8_arm64.deb", 9788,
     "f6c9ba66f5659c9373391e8b6ae515bfbd855aef2b9c29a595e6b6270881d8df", "gcc"),
    # Keep musl 1.2.5, the version the verified Bootlin SDK uses; our deprecated
    # built-in linker did not pass the musl dynamic smoke with Debian 1.2.6.
    ("pool/main/m/musl/musl_1.2.5-3.1~deb13u1_arm64.deb", 412440,
     "46cf1fcaa2d49d1573ef0ceabdb36e04a359a9a37d8e4304024f9018682e3f35", "musl"),
)
RECORD = Path("etc/bifrost-rootfs-runtime.txt")
GLIBC_FILES = frozenset("""
ld-linux-aarch64.so.1 libc.so.6 libm.so.6 libdl.so.2 libpthread.so.0 librt.so.1
libresolv.so.2 libutil.so.1 libBrokenLocale.so.1 libanl.so.1 libnsl.so.1
libmvec.so.1 libthread_db.so.1 libnss_compat.so.2 libnss_dns.so.2
libnss_files.so.2 libnss_hesiod.so.2
""".split())
GCONV_FILE = re.compile(r"[A-Za-z0-9_.+-]+\.so")
GCC_FILE = re.compile(r"lib(gcc_s|stdc\+\+|atomic)\.so(\.[0-9]+)+")
REQUIRED = ("lib/ld-linux-aarch64.so.1", "lib/libc.so.6", "lib/ld-musl-aarch64.so.1",
            "usr/lib/libgcc_s.so.1", "usr/lib/libstdc++.so.6", "usr/lib/libatomic.so.1")


def verify(blob, size, sha):
    return len(blob) == size and hashlib.sha256(blob).hexdigest() == sha


def load_package(cache, relative, size, sha, offline):
    name = PurePosixPath(relative).name
    path = cache / name
    try:
        if path.is_file():
            with path.open("rb") as file:
                blob = file.read(size + 1)
            if verify(blob, size, sha):
                return blob
    except OSError:
        if offline:
            raise
    if offline:
        raise ValueError(f"{name} is missing or damaged in {cache}; run again without --no-fetch")
    print(f"  {name} ({size / 1024**2:.2f} MiB)", flush=True)
    with urlopen(SNAPSHOT + relative, timeout=30) as response:
        blob = response.read(size + 1)
    if not verify(blob, size, sha):
        raise ValueError(f"downloaded {name} does not match its pinned size and SHA-256")
    with tempfile.NamedTemporaryFile(dir=cache, prefix="runtime-", delete=False) as file:
        try:
            file.write(blob)
            file.close()
            os.replace(file.name, path)
        finally:
            Path(file.name).unlink(missing_ok=True)
    return blob


def data_tar(deb):
    """Return the data member of a pinned Debian package. Never run its install scripts."""
    if not deb.startswith(b"!<arch>\n"):
        raise ValueError("download is not a Debian archive")
    offset = 8
    while offset + 60 <= len(deb):
        header = deb[offset:offset + 60]
        name = header[:16].decode("ascii").strip().rstrip("/")
        size = int(header[48:58])
        start, stop = offset + 60, offset + 60 + size
        if header[58:] != b"`\n" or size < 0 or stop > len(deb):
            raise ValueError("malformed Debian archive")
        if name == "data.tar.xz":
            return deb[start:stop]
        offset = stop + (size % 2)
    raise ValueError("Debian archive has no data.tar.xz")


def destination(path, family):
    if family == "musl":
        return "lib/ld-musl-aarch64.so.1" if path == "usr/lib/aarch64-linux-musl/libc.so" else None
    prefix = "usr/lib/aarch64-linux-gnu/"
    if not path.startswith(prefix):
        return None
    name = path.removeprefix(prefix)
    if family == "gcc":
        return f"usr/lib/{name}" if GCC_FILE.fullmatch(name) else None
    if name in GLIBC_FILES:
        return f"lib/{name}"
    if name.startswith("gconv/") and (name in ("gconv/gconv-modules", "gconv/gconv-modules.d/gconv-modules-extra.conf")
                                     or GCONV_FILE.fullmatch(name.removeprefix("gconv/"))):
        # glibc's built-in module search directory uses the Debian layout.
        return path
    return None


def unpack(root, deb, family):
    with tarfile.open(fileobj=io.BytesIO(data_tar(deb)), mode="r:xz") as archive:
        for entry in archive.getmembers():
            relative = destination(entry.name.removeprefix("./"), family)
            if not relative:
                continue
            target = root / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            if family == "gcc" and entry.issym() and GCC_FILE.fullmatch(entry.linkname):
                target.symlink_to(entry.linkname)
                continue
            if not entry.isfile():
                raise ValueError(f"unexpected archive entry for {relative}")
            with archive.extractfile(entry) as file:
                contents = file.read()
            if ".so" in target.name and (contents[:6] != b"\x7fELF\x02\x01" or
                                         contents[18:20] != b"\xb7\x00"):
                raise ValueError(f"{relative} is not an AArch64 ELF library")
            with target.open("xb") as file:
                file.write(contents)
            target.chmod(0o755 if target.name.startswith("ld-") else 0o644)


def record():
    return "# Pinned AArch64 runtime: " + SNAPSHOT + "\n" + "".join(
        f"{sha}  {relative}\n" for relative, _, sha, _ in PACKAGES)


def matches(root):
    try:
        return (root / RECORD).read_text() == record() and all((root / path).is_file() for path in REQUIRED)
    except OSError:
        return False


def install(root, cache, offline):
    cache.mkdir(parents=True, exist_ok=True)
    for relative, size, sha, family in PACKAGES:
        unpack(root, load_package(cache, relative, size, sha, offline), family)
    if not all((root / path).is_file() for path in REQUIRED):
        raise ValueError("the downloaded runtime is incomplete")
    if not re.search(rb"release version 2\.44\b", (root / "lib/libc.so.6").read_bytes()):
        raise ValueError("the downloaded glibc is not 2.44")
    (root / "lib/libc.so").symlink_to("ld-musl-aarch64.so.1")
    (root / "lib/libc.musl-aarch64.so.1").symlink_to("ld-musl-aarch64.so.1")
    (root / "usr/lib/gconv").symlink_to("aarch64-linux-gnu/gconv")
    (root / "etc").mkdir(exist_ok=True)
    (root / RECORD).write_text(record())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    parser.add_argument("--no-fetch", action="store_true", help="use cached archives only")
    parser.add_argument("--matches", action="store_true", help="check the installed runtime record")
    args = parser.parse_args()
    if args.matches:
        return 0 if matches(args.root) else 3
    xdg = Path(os.environ.get("XDG_CACHE_HOME", ""))
    cache = (xdg if xdg.is_absolute() else Path.home() / ".cache") / "bifrost/linux-runtime"
    print("Preparing the pinned Debian glibc 2.44 and musl runtimes (no compiler download).")
    try:
        install(args.root, cache, args.no_fetch)
    except (OSError, ValueError, tarfile.TarError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
