#!/usr/bin/env python3
"""Launch a Linux guest with an explicit desktop identity, or print its menu entry."""

import argparse
import os
from pathlib import Path
import re
import socket
import struct
import sys
import uuid
from urllib.parse import unquote

SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS / "Android"))
# Use the same desktop-entry escaping and cgroup rules as Asgard. No Android
# state or app metadata is read by these helpers.
from android_desktop import escape_value, exec_argument
from android_sessions import app_scope_name, enter_app_scope, own_cgroup, unit_escape

# Source checkouts run this file directly. An installed launcher lives in
# PREFIX/bin and pairs with the emulator from that same prefix.
PREFIX = SCRIPTS.parents[3] if SCRIPTS.parts[-4:] == ("share", "bifrost", "setup", "Scripts") else None
LAUNCHER = [str(PREFIX / "bin/bifrost-app")] if PREFIX else [sys.executable, str(Path(__file__).resolve())]
EMULATOR = PREFIX / "bin/bifrost-emu" if PREFIX else SCRIPTS.parent / "bifrost-emu"

SDL_ID_HINTS = ("SDL_APP_ID", "SDL_VIDEO_WAYLAND_WMCLASS", "SDL_VIDEO_X11_WMCLASS")
APP_ID = re.compile(r"[A-Za-z_][A-Za-z0-9_-]*(\.[A-Za-z_][A-Za-z0-9_-]*)+")


def desktop_id(value):
    if not APP_ID.fullmatch(value) or len(unit_escape(value)) > 200:
        raise argparse.ArgumentTypeError("use a dotted app ID, such as org.bifrostemu.Linux.MyApp")
    return value


def absolute(value):
    path = Path(value)
    if not path.is_absolute() or any(ord(char) < 32 or ord(char) == 127 for char in value):
        raise argparse.ArgumentTypeError("use an absolute path with no control characters")
    return str(path)


def name_value(value):
    if not value.strip():
        raise argparse.ArgumentTypeError("supply a desktop label")
    return value


def icon_value(value):
    if Path(value).is_absolute():
        return absolute(value)
    if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9_.-]*", value):
        raise argparse.ArgumentTypeError("use an icon theme name or an absolute image path")
    return value


def window_environment(app_id, inherited):
    env = dict(inherited)
    for hint in SDL_ID_HINTS:
        if not env.get(hint):
            env[hint] = app_id
    return env


def local_user_bus(environment):
    """A host bus shared with a container may see different numeric PIDs."""
    configured = environment.get("DBUS_SESSION_BUS_ADDRESS")
    if configured:
        address = re.fullmatch(r"unix:path=([^,;]+)(?:,guid=[0-9a-fA-F]+)?", configured)
        if not address:
            return False
        path = unquote(address[1])
    else:
        runtime = environment.get("XDG_RUNTIME_DIR", "")
        if not runtime.startswith("/"):
            return False
        path = os.path.join(runtime, "bus")
    if not path.startswith("/") or "\0" in path:
        return False
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as bus:
            bus.settimeout(0.2)
            bus.connect(path)
            pid, uid, _ = struct.unpack("iII", bus.getsockopt(
                socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("iII")))
        # The kernel reports PID zero for a peer invisible in our namespace.
        return (pid > 0 and uid == os.geteuid() and
                os.readlink(f"/proc/{pid}/ns/pid") == os.readlink("/proc/self/ns/pid"))
    except OSError:
        return False


def entry_text(app_id, name, icon, no_display, emulator, cwd, command):
    args = [*LAUNCHER, "run", "--id", app_id, "--emulator", emulator]
    if cwd:
        args.extend(("--cwd", cwd))
    args.extend(("--", *command))
    lines = ["[Desktop Entry]", "Type=Application", "Version=1.5",
             "Name=" + escape_value(name),
             "Exec=" + " ".join(exec_argument(arg) for arg in args),
             "StartupWMClass=" + app_id, "Terminal=false"]
    if icon:
        lines.append("Icon=" + escape_value(icon))
    if no_display:
        lines.append("NoDisplay=true")
    return "\n".join(lines) + "\n"


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    divider = argv.index("--") if "--" in argv else len(argv)
    parser = argparse.ArgumentParser(description=__doc__, epilog="Pass the usual Bifrost arguments after --.")
    sub = parser.add_subparsers(dest="action", required=True)
    run = sub.add_parser("run", help="launch with the selected desktop identity")
    entry = sub.add_parser("desktop", help="print an ID.desktop entry; does not install it")
    for action in (run, entry):
        action.add_argument("--id", required=True, type=desktop_id)
        action.add_argument("--emulator", type=absolute, default=str(EMULATOR))
        action.add_argument("--cwd", type=absolute, help="working directory for the guest command")
    entry.add_argument("--name", required=True, type=name_value)
    entry.add_argument("--icon", type=icon_value)
    entry.add_argument("--no-display", action="store_true", help="hide the entry from the application menu")
    config = parser.parse_args(argv[:divider])
    command = argv[divider + 1:]
    if not command:
        parser.error("provide a Linux guest and any emulator options after --")
    if config.action == "desktop":
        if any(ord(char) < 32 or ord(char) == 127 for arg in command for char in arg):
            parser.error("desktop entry arguments cannot contain control characters")
        print(entry_text(config.id, config.name, config.icon, config.no_display,
                         config.emulator, config.cwd, command), end="")
        return 0
    try:
        if not os.path.isfile(config.emulator) or not os.access(config.emulator, os.X_OK):
            parser.error("emulator is not executable: " + config.emulator)
        if config.cwd:
            os.chdir(config.cwd)
        # Keep limits from custom scopes. Only a launcher already in another
        # desktop app's scope moves; without user systemd the launch still works.
        token = uuid.uuid4().hex[:12]
        if app_scope_name(own_cgroup(), config.id, token) and local_user_bus(os.environ):
            enter_app_scope(config.id, token)
        os.execve(config.emulator, [config.emulator, *command], window_environment(config.id, os.environ))
    except OSError as error:
        parser.exit(1, f"could not launch Bifrost: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
