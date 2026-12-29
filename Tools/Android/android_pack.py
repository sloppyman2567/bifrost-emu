"""Make the Android pack: the pinned LineageOS image cut down to the files Asgard's setup takes from it.

Setup downloads the pack (android_media.PACK_URL) instead of the whole image. The pack is an ext4 image with the same
paths, so the provisioners read it as they read the original, and check the same digests afterwards. Which files go in is
not a list to maintain: this runs the provisioners against the original image with a debugfs that notes what they ask for.

    python3 Tools/Android/android_pack.py --output build/android-pack

Only the maintainer runs this, when the image or what setup takes from it changes. Then put the printed size and digest
in android_media.py, raise PACK_REVISION, and upload the files to the pack's own GitHub release.
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

import android_framework
import android_media
from android_media import ROOT, digest

# Android's own list of the licenses of the system's files. The APEX modules and WebView carry theirs inside.
LICENSES = "/system/etc/NOTICE.xml.gz"
# Read by the optional URI boot image (android_framework.build_uri_framework), which takes a compiler run to record.
OPTIONAL = ("/system/etc/boot-image.prof", "/system/etc/dirty-image-objects")
RECORDER = """#!/bin/sh
[ "$1" = -R ] && printf '%s\\t%s\\n' "$3" "$2" >> "$BIFROST_PACK_LOG"
exec "$BIFROST_PACK_DEBUGFS" "$@"
"""
EPOCH = 1230768000  # 2009-01-01, the date Android's build gives every file
UUID = "b1f20574-0015-4000-8000-000000000001"


def debugfs(image, command, cwd=None):
    return subprocess.run(["debugfs", "-R", command, str(image)], cwd=cwd, capture_output=True, text=True, check=True).stdout


def requested(archive, work):
    """The debugfs commands that a whole setup sends to the original image."""
    tools, log = work / "tools", work / "requests"
    tools.mkdir()
    (tools / "debugfs").write_text(RECORDER)
    (tools / "debugfs").chmod(0o755)
    saved = dict(os.environ)
    os.environ.update(BIFROST_PACK_LOG=str(log), BIFROST_PACK_DEBUGFS=shutil.which("debugfs"),
                      PATH=f"{tools}{os.pathsep}{os.environ['PATH']}")
    try:
        android_framework.install(work / "framework", work / "art", archive)
        android_media.install(work / "media", archive)
    finally:
        os.environ.clear()
        os.environ.update(saved)
    # The original is the only image with this name; the modules inside it are unpacked under names of their own.
    return sorted({line.split("\t", 1)[1] for line in log.read_text().splitlines()
                   if Path(line.split("\t", 1)[0]).name == "system.img"})


def wanted(commands):
    """The paths in those commands, and which of them are whole directories."""
    files, trees = {LICENSES, *OPTIONAL}, set()
    for command in commands:
        words = command.split()
        if words[0] in ("dump", "stat"):
            files.add(words[1])
        elif words[0] == "rdump":
            trees.add(words[1])
        elif words[0] != "ls":  # a listing shows what the other commands then ask for
            raise ValueError(f"The pack does not know this request: {command}")
    return sorted(files), sorted(trees)


def kind(image, path):
    """("regular" | "directory" | "symlink", link target) of an inode of the image, or None."""
    text = debugfs(image, f"stat {path}")
    found = re.search(r"Type: (\w+)", text)
    link = re.search(r'Fast link dest: "([^"]*)"', text)
    return (found[1], link[1] if link else None) if found else None


def place(image, path, root):
    """Copy a file or link to the same place under `root`, with the directory links on the way to it."""
    parts, at = path.strip("/").split("/"), ""
    for depth, part in enumerate(parts, 1):
        found = kind(image, f"{at}/{part}")
        if found is None:
            return False  # setup asks whether some files are there
        target = root / f"{at}/{part}".lstrip("/")
        if found[0] == "symlink":
            target.parent.mkdir(parents=True, exist_ok=True)
            if not target.is_symlink():
                target.symlink_to(found[1])
            if depth == len(parts):
                return True
            at = os.path.normpath(os.path.join(at or "/", found[1])).rstrip("/")
            continue
        at = f"{at}/{part}"
        if depth == len(parts):
            target.parent.mkdir(parents=True, exist_ok=True)
            debugfs(image, f"dump -p {at} {target.name}", cwd=target.parent)
            if not target.is_file():
                raise ValueError(f"Cannot copy {path} from the image")
    return True


def make_filesystem(root, output):
    """An ext4 image of `root` whose bytes depend on its contents alone, with only features that an old debugfs reads."""
    paths = [root, *root.rglob("*")]
    for path in paths:
        if not path.is_symlink():
            path.chmod(path.stat().st_mode | (0o700 if path.is_dir() else 0o400))
        os.utime(path, (EPOCH, EPOCH), follow_symlinks=False)
    blocks = sum(-(-path.lstat().st_size // 4096) + 1 for path in paths)
    subprocess.run(["mke2fs", "-q", "-t", "ext4", "-b", "4096", "-I", "256", "-m", "0", "-N", str(len(paths) + 64), "-U", UUID,
                    "-O", "none,extent,filetype,sparse_super,large_file,dir_index",
                    "-E", f"root_owner=0:0,hash_seed={UUID},lazy_itable_init=0", "-d", str(root), str(output),
                    str(blocks + blocks // 50 + 4096)], check=True, env={**os.environ, "SOURCE_DATE_EPOCH": str(EPOCH)})


def build(archive, output):
    for tool in ("debugfs", "mke2fs", "xz"):
        if not shutil.which(tool):
            raise ValueError(f"{tool} is required to make the Android pack")
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".android-pack-", dir=output) as directory:
        work = Path(directory)
        files, trees = wanted(requested(archive, work))
        image, _ = android_media.extract_system(archive, work)
        root = work / "root"
        root.mkdir()
        copied = [path for path in files if place(image, path, root)]
        for tree in trees:
            (root / tree.strip("/")).parent.mkdir(parents=True, exist_ok=True)
            debugfs(image, f"rdump {tree} .", cwd=(root / tree.strip("/")).parent)
        system = work / "pack.img"
        make_filesystem(root, system)
        # Fixed blocks, so that the number of threads does not change the result.
        target = output / android_media.PACK_NAME
        with target.open("wb") as stream:
            subprocess.run(["xz", "--stdout", "--threads=4", "--block-size=192MiB", "--lzma2=preset=9,dict=64MiB",
                            str(system)], stdout=stream, check=True)
        (output / "files.txt").write_text("".join(
            f"{path.stat().st_size:>10} /{path.relative_to(root)}\n" for path in sorted(root.rglob("*"))
            if path.is_file() and not path.is_symlink()))
    print(f"{target}\n  {len(copied)} files and {len(trees)} folders taken\n"
          f"PACK_SIZE = {target.stat().st_size}\nPACK_SHA256 = \"{digest(target)}\"")
    return target


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--output", type=Path, default=ROOT / "build/android-pack")
    parser.add_argument("--archive", type=Path, help="the original image, when not in the download cache")
    args = parser.parse_args()
    build(android_media.original_archive(args.archive), args.output.resolve())
