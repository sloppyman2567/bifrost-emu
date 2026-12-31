"""Expansion files (OBB): the packs of data some games keep beside their APK, in /sdcard/Android/obb/PACKAGE.

Google Play names them main.VERSION.PACKAGE.obb and patch.VERSION.PACKAGE.obb, where VERSION is the version code of the
APK they were first uploaded with (https://developer.android.com/google/play/expansion-files).
"""
import os
import re
import shutil
from pathlib import Path, PurePosixPath

NAME = re.compile(r"(main|patch)\.([0-9]{1,10})\.([A-Za-z0-9_]+(?:\.[A-Za-z0-9_]+)+)\.obb")
FOLDER = "storage/emulated/0/Android/obb"
ROOTS = ("rootfs", "managed/rootfs")       # the installed root, and the one a managed app runs in
SPARE = 256 * 1024 * 1024                  # left free on the disk


def parse(name):
    """(kind, version, package) of an expansion file's name, or None."""
    match = NAME.fullmatch(name)
    return (match[1], int(match[2]), match[3]) if match else None


def required(name):
    found = parse(name)
    if found is None:
        raise ValueError(f"{name} doesn't have the name of a data file. It must be like main.123.com.example.game.obb")
    return found


def members(entries, package):
    """The expansion files of `package` in a bundle, as {file name: archive member}. An .xapk keeps them in Android/obb/PACKAGE."""
    found = {}
    for item in entries:
        path = PurePosixPath(item.filename)
        if item.is_dir():
            continue
        named = parse(path.name)
        if str(path.parent) != "Android/obb/" + package and (named is None or named[2] != package):
            continue
        if path.name in found:
            raise ValueError("Bundle has two data files called " + path.name)
        found[path.name] = item
    return found


def check_room(directory, size):
    free = shutil.disk_usage(directory).free
    if free < size + SPARE:
        raise ValueError(f"Not enough disk space: the game's data needs {size / 1e9:.1f} GB and {free / 1e9:.1f} GB is free")


def publish(app, package, files, version_code):
    """Move staged files ({name: path}, on the app's own disk) to where the app looks for them, stored once for all its roots
    where the filesystem has hard links.

    As Google Play does on an update, an older file of the same kind goes, unless the installed version is too old for
    the new one.
    """
    if not files:
        return
    for relative in ROOTS:
        root = app / relative
        if root.is_symlink() or not root.is_dir():
            continue
        folder = root / FOLDER / package
        # The app can put links into its own storage.
        if folder.resolve() != root.resolve() / FOLDER / package:
            raise ValueError("Refusing redirected app storage: " + package)
        folder.mkdir(parents=True, exist_ok=True)
        for name, staged in files.items():
            incoming = folder / f".{name}.installing"
            incoming.unlink(missing_ok=True)
            try:
                os.link(staged, incoming)
            except OSError:                    # a filesystem without hard links
                shutil.copyfile(staged, incoming)
            incoming.replace(folder / name)
            new = parse(name)
            for old in list(folder.iterdir()) if new and new[1] <= version_code else ():
                found = parse(old.name)
                if found and found[0] == new[0] and found[2] == package and found[1] < new[1]:
                    old.unlink()
    for staged in files.values():
        Path(staged).unlink()
