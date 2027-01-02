"""Android packages in the file manager: their icon, and Asgard as a program that opens them.

Three files under an install's share folder, where desktops look: the icon, the file types, and a desktop entry that isn't in the menu.
An .apk has a type on every desktop (shared-mime-info); .apkm, .apks and .xapk get one here. The program someone chose for a type
stays their default.
"""
import os
from pathlib import Path
import shutil
import subprocess

import android_desktop

ICON = "bifrost-android-package"
APK, BUNDLE = "application/vnd.android.package-archive", "application/x-android-package-bundle"
ENTRY = Path("applications/bifrost-android-package.desktop")
TYPES = Path("mime/packages/bifrost-android-package.xml")
PICTURE = Path(f"icons/hicolor/scalable/mimetypes/{ICON}.svg")
TYPES_TEXT = f"""<?xml version="1.0" encoding="UTF-8"?>
<mime-info xmlns="http://www.freedesktop.org/standards/shared-mime-info">
  <mime-type type="{APK}">
    <icon name="{ICON}"/>
  </mime-type>
  <mime-type type="{BUNDLE}">
    <comment>Android package with its parts</comment>
    <sub-class-of type="application/zip"/>
    <icon name="{ICON}"/>
    <glob pattern="*.apkm"/>
    <glob pattern="*.apks"/>
    <glob pattern="*.xapk"/>
  </mime-type>
</mime-info>
"""


def entry_text(command):
    return ("[Desktop Entry]\nType=Application\nVersion=1.5\nName=Asgard\nComment=Install Android apps with Bifrost\n"
            f"Exec={android_desktop.exec_argument(str(command))} launcher %F\nIcon={ICON}\nTerminal=false\nNoDisplay=true\n"
            f"MimeType={APK};{BUNDLE};\n")


def register(share, command):
    """Write the files for the install whose share folder and `asgard` command these are."""
    texts = {ENTRY: entry_text(command), TYPES: TYPES_TEXT,
             PICTURE: Path(__file__).with_name("android-package-icon.svg").read_text(encoding="utf-8")}
    changed = False
    for name, text in texts.items():
        path = share / name
        if not path.is_symlink() and path.is_file() and path.read_text(encoding="utf-8", errors="replace") == text: continue
        path.parent.mkdir(parents=True, exist_ok=True)
        with android_desktop.staging_file(path) as temporary:
            temporary.write_text(text, encoding="utf-8")
            temporary.chmod(0o644)
            temporary.replace(path)
        changed = True
    if changed: refresh(share)


def remove(share):
    found = [path for path in (share / ENTRY, share / TYPES, share / PICTURE) if path.is_file() or path.is_symlink()]
    for path in found: path.unlink()
    if found: refresh(share)


def refresh(share):
    """Tell the desktop's lists, which some desktops read instead of the files."""
    for program, folder in (("update-mime-database", share / "mime"), ("update-desktop-database", share / "applications")):
        if shutil.which(program) is None or not folder.is_dir(): continue
        try: subprocess.run([program, str(folder)], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL, timeout=60)
        except (OSError, subprocess.SubprocessError): pass
    try: os.utime(share / "icons/hicolor")      # an icon cache older than the folder is not used
    except OSError: pass
