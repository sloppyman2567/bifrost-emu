"""Provision real ARM64 Media NDK libraries from a checksum-pinned LineageOS image.

The base image is a vanilla LineageOS 22.2 (Android 15) arm64 GSI, built without Google apps by AndyYan
(lineage_build_unified) and published on SourceForge. LineageOS is Apache-2.0. Google's Android SDK system
images and images that bundle Google apps are not used: their licenses forbid redistribution.

Setup downloads the pack, that image cut down to the files taken from it (android_pack.py), from our GitHub.

The SDK/NDK link stubs are never installed. Platform dependencies live in their
own linker namespace; only libmediandk.so is exposed to the app namespace.
"""

import hashlib
import http.client
import json
import lzma
import os
from pathlib import Path
import re
import gzip
import shutil
import subprocess
import tempfile
import zipfile

import file_digests
import download_progress

ROOT = Path(__file__).resolve().parents[2]
SOURCE = "lineage-22.2-20250621-UNOFFICIAL-gsi_arm64_vN"
# SourceForge's own link picks a mirror; one connection there is often throttled to a few hundred KiB/s, so the
# image comes in parallel ranges from these mirrors first (download_progress.fetch_ranges), and from URL if they fail.
URL = f"https://sourceforge.net/projects/andyyan-gsi/files/lineage-22-light/{SOURCE}.img.gz/download"
MIRRORS = tuple(f"https://{mirror}.dl.sourceforge.net/project/andyyan-gsi/lineage-22-light/{SOURCE}.img.gz"
                for mirror in ("gigenet", "netix", "cytranet"))
IMAGE_SIZE = 1086466161
IMAGE_SHA256 = "f13a0caafa4c936ffd79a361402c83591b25fc772bd22e57f44a11a5d706b855"
# The same image cut down to what setup takes from it (android_pack.py), from a release of its own that every Bifrost
# version can use. Setup downloads this one, and the whole image only when GitHub fails.
PACK_REVISION = 1
PACK_NAME = f"android-15-files-{PACK_REVISION}.img.xz"
PACK_URL = f"https://github.com/sloppyman2567/bifrost-emu/releases/download/android-15-files/{PACK_NAME}"
PACK_SIZE = 342037796
PACK_SHA256 = "b64990e6af50892a27506407aeaff71b2bf336363c94f44c448099dc5c211ec5"
CACHE_ENV = "BIFROST_MEDIA_CACHE"  # where the image is kept, when not the checkout's build/android-media-source
MAX_SYSTEM_IMAGE = 8 << 30
# The archive carries no NOTICE of its own; this is the provenance every bundle keeps.
NOTICE = (f"{SOURCE}\n{URL}\nsha256 {IMAGE_SHA256}\n\n"
          "A vanilla (no Google apps) LineageOS GSI built by AndyYan. LineageOS is distributed under the Apache "
          "License, Version 2.0; every file keeps its own copyright and license notice.\n".encode())
FILES_SHA256 = "bd6e1e60d27afd9348f2b18e59432704b27b3abac1e134dff900bd637f384aed"
BIONIC = {"libc.so", "libm.so", "libdl.so", "libdl_android.so"}
LIBRARY = re.compile(r"[A-Za-z0-9_.+@-]+\.so\Z")
BIONIC_LINKS = {f"system/lib64/{name}":
                {"link": f"../../apex/com.android.runtime/lib64/bionic/{name}"}
                for name in ("libc.so", "libm.so", "libdl.so")}


def without_bionic_links(files):
    """Validate derived compatibility links while preserving the image pin."""
    result = dict(files)
    for name, expected in BIONIC_LINKS.items():
        if name in result and result.pop(name) != expected:
            raise ValueError(f"Modified Bionic compatibility link: {name}")
    return result


def install_bionic_links(root):
    """Expose Android's legacy paths without duplicating Bionic libraries."""
    # Preflight every path before writing, including symlinked ancestors.
    for name, value in BIONIC_LINKS.items():
        path = root / name
        for parent in path.relative_to(root).parents:
            if (root / parent).is_symlink():
                raise ValueError(f"Redirected Bionic directory: {parent}")
        target = root / "apex/com.android.runtime/lib64/bionic" / path.name
        for parent in target.relative_to(root).parents:
            if (root / parent).is_symlink():
                raise ValueError(f"Redirected Bionic directory: {parent}")
        if target.is_symlink() or not target.is_file():
            raise ValueError(f"Missing canonical Bionic library: {target}")
        if path.is_symlink():
            if str(path.readlink()) != value["link"]:
                raise ValueError(f"Modified Bionic compatibility link: {name}")
        elif path.exists():
            raise ValueError(f"Refusing to replace Bionic compatibility path: {name}")
    for name, value in BIONIC_LINKS.items():
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        if not path.is_symlink():
            path.symlink_to(value["link"])


def update_bionic_inventory(root, metadata, manifest):
    """Upgrade a verified root; accept interrupted link-only upgrades on retry."""
    install_bionic_links(root)
    files = {**metadata["files"], **BIONIC_LINKS}
    return update_inventory(metadata, manifest, files)


def update_inventory(metadata, manifest, files):
    if files != metadata["files"]:
        metadata["files"] = files
        with tempfile.NamedTemporaryFile(mode="w", dir=manifest.parent.parent, delete=False) as stream:
            temporary = Path(stream.name)
            try:
                stream.write(json.dumps(metadata, indent=2) + "\n")
                stream.close()
                # NamedTemporaryFile is 0600; keep a fresh provision's mode so other
                # users of a shared (installed) runtime can still verify it.
                temporary.chmod(0o644)
                temporary.replace(manifest)
            finally:
                temporary.unlink(missing_ok=True)
    return metadata


def digest(path):
    return file_digests.digest(path)


def verify_files(files):
    if not isinstance(files, dict) or len(files) != 160:
        raise ValueError("Invalid Media NDK file set")
    serialized = json.dumps(files, sort_keys=True, separators=(",", ":")).encode()
    if hashlib.sha256(serialized).hexdigest() != FILES_SHA256:
        raise ValueError("Media NDK file set does not match the pinned image")


def verify(root):
    manifest = root / "media.json"
    if manifest.is_symlink() or manifest.stat().st_size > 128 * 1024:
        raise ValueError("Invalid Media NDK manifest")
    metadata = json.loads(manifest.read_text())
    if metadata.get("schema_version") != 1 or metadata.get("image_sha256") != IMAGE_SHA256:
        raise ValueError("Unknown Android media image")
    files = metadata.get("files")
    verify_files(files)
    for name, value in files.items():
        path = root / name
        if path.is_symlink() or digest(path) != value:
            raise ValueError(f"Modified Media NDK file: {name}")
    return metadata


def arm64_elf(path):
    """Whether `path` is an ARM64 ELF64 file, the only kind the guest can load here."""
    with path.open("rb") as stream:
        header = stream.read(20)
    return header[:6] == b"\x7fELF\x02\x01" and header[18:20] == b"\xb7\0"


def needed(path):
    if not arm64_elf(path):
        raise ValueError(f"Media dependency is not ARM64 ELF64: {path.name}")
    result = subprocess.run(["readelf", "--wide", "--dynamic", str(path)],
                            capture_output=True, text=True, check=True, timeout=30)
    return re.findall(r"\(NEEDED\).*\[([^\]]+)\]", result.stdout)


def dump(image, remote, target, max_size=64 * 1024 * 1024):
    target.parent.mkdir(parents=True, exist_ok=True)
    # debugfs parses its command separately from shell argv. Use a fixed safe
    # basename and cwd so workspace paths containing spaces need no quoting.
    subprocess.run(["debugfs", "-R", f"dump {remote} {target.name}", str(image.resolve())],
                   cwd=target.parent, capture_output=True, check=True, timeout=30)
    # debugfs can return zero when a requested inode is absent.
    if not target.is_file() or target.stat().st_size > max_size:
        raise ValueError(f"Cannot extract bounded Android file: {remote}")


def copy_bytes(source, output, length, label=None):
    """Copy `length` bytes; with a label (a download) show its progress."""
    progress = download_progress.Progress(label, length) if label else None
    while length:
        block = source.read(min(length, 1024 * 1024))
        if not block:
            raise ValueError("Truncated Android image")
        output.write(block)
        length -= len(block)
        if progress:
            progress.advance(len(block))
    if progress:
        progress.finish()


def media_cache():
    """Where the pinned download is kept: `BIFROST_MEDIA_CACHE` when set, else the checkout's
    build/android-media-source.

    The installer AppImage points it at a folder under the user's cache, which outlives the staging tree the install
    runs from: an install that needs the image again resumes the download instead of starting over."""
    override = os.environ.get(CACHE_ENV)
    return Path(override).expanduser() if override else ROOT / "build/android-media-source"


def original_archive(archive=None):
    """The whole pinned image: `archive`, or the one in the cache, downloaded when it is not there."""
    if archive is None:
        archive = media_cache() / f"{SOURCE}.img.gz"
        if not archive.exists():
            download_progress.announce(f"Downloading Android ({IMAGE_SIZE / 1e9:.1f} GB)")
            # An interrupted download keeps its ranges in .img.gz.part.N and is resumed by the next run.
            download_progress.fetch_ranges(MIRRORS, archive, "LineageOS 22.2 system image", IMAGE_SIZE,
                                           check=download_progress.sha256_check(IMAGE_SHA256, "Android image"),
                                           fallback=URL)
    return archive


def image_archive(archive):
    """A checked archive to provision from: `archive`, the pack or the whole image in the cache, or a new download."""
    if archive is None:
        cache = media_cache()
        cache.mkdir(parents=True, exist_ok=True)
        pack = cache / PACK_NAME
        if not pack.exists() and not (cache / f"{SOURCE}.img.gz").exists():
            download_progress.announce(f"Downloading Android ({PACK_SIZE / 1e6:.0f} MB)")
            try:
                download_progress.fetch_ranges([PACK_URL], pack, "Android files", PACK_SIZE,
                                               check=download_progress.sha256_check(PACK_SHA256, "Android files"))
            except (OSError, ValueError, http.client.HTTPException) as error:
                print(f"The Android files could not be downloaded from GitHub ({error}); taking the whole image instead",
                      flush=True)
        archive = pack if pack.exists() else original_archive()
    download_progress.announce("Checking the Android download")
    if (archive.stat().st_size, digest(archive)) not in ((PACK_SIZE, PACK_SHA256), (IMAGE_SIZE, IMAGE_SHA256)):
        raise ValueError("Pinned LineageOS image SHA-256 mismatch")
    return archive


def extract_system(archive, temporary):
    """Extract the system filesystem from an already verified archive: the pack (xz) or the LineageOS image (gzip).

    The pinned GSI is one raw ext4 image holding the whole Android root, with product and
    system_ext as directories under /system (and links at the root), so the partitions the framework installs
    are read from this same image.
    """
    download_progress.announce("Unpacking Android")
    disk = temporary / "system.img"
    with archive.open("rb") as stream:
        packed = stream.read(6) == b"\xfd7zXZ\0"
    with (lzma if packed else gzip).open(archive, "rb") as source, disk.open("wb") as output:
        written = 0
        while block := source.read(1 << 20):
            written += len(block)
            if written > MAX_SYSTEM_IMAGE:
                raise ValueError("Unexpected Android system image size")
            output.write(block)
    with disk.open("rb") as image:
        image.seek(1080)  # ext4 superblock magic, s_magic at offset 56 of the block at 1024
        if image.read(2) != b"\x53\xef":
            raise ValueError("The Android system image is not ext4")
    return disk, NOTICE


class SystemImage:
    """The pinned Android image for one setup: downloaded, checked and unpacked when a part of it is first needed, and only
    once, however many parts are taken from it. The unpacked copy is gigabytes: it is kept in `directory`, beside the tree
    it is for, and removed when the `with` block ends."""

    def __init__(self, archive, directory):
        self.archive, self.directory = archive, Path(directory)
        self.work = self.unpacked = None

    def __enter__(self):
        return self

    def __exit__(self, *_):
        if self.work is not None:
            self.work.cleanup()

    def unpack(self):
        """The ext4 system image, for debugfs, and the image's notice."""
        if self.unpacked is None:
            archive = image_archive(self.archive)
            self.directory.mkdir(parents=True, exist_ok=True)
            self.work = tempfile.TemporaryDirectory(prefix=".android-image-", dir=self.directory)
            self.unpacked = extract_system(archive, Path(self.work.name))
        return self.unpacked


def install(destination, archive=None):
    if destination.exists():
        return verify(destination)
    for tool in ("debugfs", "readelf"):
        if not shutil.which(tool):
            raise ValueError(f"{tool} is required to extract real Android media libraries")
    archive = image_archive(archive)
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".android-media-", dir=destination.parent) as work:
        temporary = Path(work)
        staging = temporary / "bundle"
        staging.mkdir()
        system, notice = extract_system(archive, temporary)
        (staging / "NOTICE.txt").write_bytes(notice)
        apex = temporary / "i18n.apex"
        dump(system, "/system/apex/com.android.i18n.apex", apex)
        with zipfile.ZipFile(apex) as package:
            member = package.getinfo("apex_payload.img")
            if member.file_size > 64 * 1024 * 1024:
                raise ValueError("Oversized i18n payload")
            i18n = temporary / "i18n.img"
            i18n.write_bytes(package.read(member))
        i18n_libraries = {"libandroidicu.so", "libicuuc.so", "libicui18n.so"}
        queue = ["libmediandk.so"]
        seen = set()
        while queue:
            name = queue.pop()
            if name in seen or name in BIONIC:
                continue
            if not LIBRARY.fullmatch(name) or len(seen) >= 256:
                raise ValueError("Invalid or oversized Media NDK dependency graph")
            seen.add(name)
            target = staging / "lib64" / name
            if name in i18n_libraries:
                dump(i18n, "/lib64/" + name, target)
            else:
                dump(system, "/system/lib64/" + name, target)
            queue.extend(needed(target))
        dump(i18n, "/etc/icu/icudt75l.dat", staging / "icu/icudt75l.dat")
        files = {str(path.relative_to(staging)): digest(path)
                 for path in sorted(staging.rglob("*")) if path.is_file()}
        verify_files(files)
        metadata = {"schema_version": 1, "url": URL, "image_sha256": IMAGE_SHA256,
                    "purpose": "Real Media NDK dependencies; Android media services not included",
                    "files": files}
        (staging / "media.json").write_text(json.dumps(metadata, indent=2) + "\n")
        staging.rename(destination)
    return metadata


def linker_configuration():
    return (
        "additional.namespaces = media\n"
        "namespace.default.links = media\n"
        "namespace.default.link.media.shared_libs = libmediandk.so\n"
        "namespace.media.isolated = true\n"
        "namespace.media.search.paths = /system/lib64/media\n"
        "namespace.media.permitted.paths = /system/lib64/media:/apex/com.android.i18n\n"
        "namespace.media.links = default\n"
        "namespace.media.link.default.shared_libs = libc.so:libm.so:libdl.so:libdl_android.so\n"
    )


def guest_path(name):
    if name.startswith("lib64/"):
        return "system/lib64/media/" + name.removeprefix("lib64/")
    if name.startswith("icu/"):
        return "apex/com.android.i18n/etc/" + name
    if name == "NOTICE.txt":
        return "system/lib64/media/NOTICE.txt"
    raise ValueError("Invalid media bundle path")


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", type=Path, default=ROOT / "build/android-media")
    parser.add_argument("--archive", type=Path)
    args = parser.parse_args()
    metadata = install(args.output, args.archive)
    print(f"Verified real Android Media NDK: {len(metadata['files']) - 2} libraries in {args.output}")
