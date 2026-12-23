"""Prepare a native Linux launch target and hand it to Steam, which adds it to the chosen account."""

import hashlib
import os
from pathlib import Path
import platform
import shlex
import shutil
import stat
import subprocess
import sys
import urllib.parse

import android_desktop
import android_paths

ADD_REQUEST = "/tmp/addnonsteamgamefile"  # the name Steam looks for


def is_steamos():
    """Read the distribution ID, not the current desktop session or the presence of Steam."""
    try:
        return platform.freedesktop_os_release().get("ID") == "steamos"
    except OSError:
        return False


def steam_available():
    """A best-effort client check, without reading profiles or starting Steam."""
    try:
        if shutil.which("steam"):
            return True
    except OSError:
        pass
    for path in (
        Path("/usr/share/applications/steam.desktop"),
        android_paths.data_home().parent / "flatpak/exports/share/applications/com.valvesoftware.Steam.desktop",
        Path("/var/lib/flatpak/exports/share/applications/com.valvesoftware.Steam.desktop"),
    ):
        try:
            if path.is_file():
                return True
        except OSError:
            pass  # An unavailable export should not stop manual shortcut preparation.
    return False


def launcher_argv():
    """Use this installation's wrapper so an AppImage install keeps its bundled Python."""
    if android_paths.installed():
        wrapper = android_paths.ROOT.parents[2] / "bin/asgard"
        if not wrapper.is_file() or not os.access(wrapper, os.X_OK):
            raise ValueError("This Asgard install is missing its launcher. Reinstall Asgard before preparing a shortcut.")
        return [str(wrapper)]
    return [sys.executable, str(android_paths.ROOT / "Scripts/Android/asgard.py")]


def private_directory(path):
    """Walk from root before creating anything below a directory that another user could replace."""
    if not path.is_absolute() or ".." in path.parts:
        raise ValueError("Use an absolute Asgard data directory without parent-directory components.")
    uid = os.getuid()
    for current in (*reversed(path.parents), path):
        try:
            info = current.lstat()
        except FileNotFoundError:
            current.mkdir(mode=0o700, exist_ok=True)
            info = current.lstat()
        owners = (uid,) if current == path else (0, uid)
        if not stat.S_ISDIR(info.st_mode) or info.st_uid not in owners or (info.st_mode & 0o022):
            raise ValueError(f"Refusing to write a shortcut through {current}. Use a data directory without symlinks or shared writable parents.")


def existing_target(path, expected):
    """Do not replace a different script, even if it matches our filename."""
    try:
        info = path.lstat()
    except FileNotFoundError:
        return False
    if (stat.S_ISREG(info.st_mode) and info.st_uid == os.getuid()
            and (info.st_mode & 0o700) == 0o700 and not (info.st_mode & 0o022)
            and info.st_size == len(expected) and path.read_bytes() == expected):
        return True
    raise ValueError(f"A different file already exists at {path}. It was left alone.")


def prepare_target(state, emu, app=None):
    """Create one stable, executable target per install, library, emulator and selected app.

    Repeat clicks reuse the same file. No Steam account selection, process or data is involved.
    """
    state = Path(state).resolve()
    emu = Path(os.path.abspath(emu))  # keep a stable symlink across emulator updates
    if not emu.is_file() or not os.access(emu, os.X_OK):
        raise ValueError(f"The configured Bifrost executable is missing or not executable: {emu}")
    args = [*launcher_argv(), "--state-root", str(state), "--emu", str(emu)]
    if app is None:
        args.append("launcher")
        name = "Asgard Library.sh"
    else:
        if not android_desktop.launchable(app):
            raise ValueError("Choose an installed, launchable game.")
        package = app["package"]
        args += ["run", package]   # Keep the game in the foreground for the host client.
        name = f"Asgard - {package}.sh"

    # Reusing one filename for a different checkout, library or emulator would silently
    # change the target of an existing Steam shortcut. Name by launch arguments, not app title.
    key = hashlib.sha256(os.fsencode("\0".join(args))).hexdigest()[:24]
    home = android_paths.data_home()
    base = home / "steam-shortcuts"
    directory = base / key
    path = directory / name
    if any(c in text for text in [*args, str(path)] for c in "\r\n"):
        raise ValueError("Steam shortcut paths must not contain a line break.")
    expected = os.fsencode("#!/bin/sh\n# Prepared by Asgard for manual import in Steam.\nexec " + shlex.join(args) + "\n")
    private_directory(directory)
    if not existing_target(path, expected):
        with android_desktop.staging_file(path) as temporary:
            temporary.write_bytes(expected)
            temporary.chmod(0o700)
            try:
                os.link(temporary, path)  # publish without replacing a file another invocation made
            except FileExistsError:
                if not existing_target(path, expected):
                    raise ValueError("The shortcut was removed while it was being prepared. Try again.") from None
    return path


def add_command(path):
    """The link that makes the Steam client add this file, or None without one. SteamOS's own steamos-add-to-steam opens the same
    link, but refuses scripts since shared-mime-info calls them text/x-shellscript."""
    program = shutil.which("steam")
    return None if program is None else [program, "steam://addnonsteamgame/" + urllib.parse.quote(str(path), safe="")]


def add_to_steam(path, popen=subprocess.Popen, request=ADD_REQUEST):
    """Hand the file to Steam, which adds it to the account that is signed in. Steam doesn't say whether it took the file, and the
    command stays open for as long as a client it had to start."""
    command = add_command(path)
    if command is None:
        raise ValueError("Steam wasn't found.")
    # Goes with the link, as in SteamOS's command; it must be there first.
    os.close(os.open(request, os.O_WRONLY | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600))
    os.utime(request, follow_symlinks=False)
    popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)


def instructions(path, *, steamos=None, has_steam=None):
    if steamos is None:
        steamos = is_steamos()
    if has_steam is None:
        has_steam = steam_available()
    lines = ["Launch target: " + str(path)]
    if not has_steam:
        lines.append("Steam wasn't found. Use these steps once you have the Steam client.")
    if steamos:
        lines.append("On SteamOS, open Steam → Power → Switch to Desktop first.")
    lines += ["In Steam Desktop, sign in to the account you want to use.",
              "Choose Games → Add a Non-Steam Game to My Library, browse to this file and add it.",
              "If the shortcut is already in this library, keep using it instead of adding another.",
              "Asgard did not change your Steam library."]
    return "\n".join(lines)
