"""Desktop app library using the same CLI and process supervisor as terminal launches."""
import faulthandler
import functools
import html
import hashlib
import json
import logging
import os
from pathlib import Path
import re
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import textwrap
import time

import android_benchmark
import android_crash
import android_gamepad
import android_paths
import android_updates
from android_package import PACKAGE, ROOT
from android_settings import (BACK_KEYS, DEVICE_PROPERTIES, DISK_CACHE_LIMIT, DISK_CACHE_LIMITS, disk_cache_folder, disk_cache_used, ENTER_KEYS, GPU_NAMES, GRAPHICS_APIS, GRAPHICS_CARDS, JIT_CARRIES, JIT_DISK_CACHE_SIZES, JIT_DISK_CACHES, JIT_QUICK_STARTS, JIT_REGIONS, NETWORKS, PHONES, RESOLUTIONS, ROTATIONS, FRAME_RATES, STATS_MODES, WHEELS, WINDOW_MODES,
                              CONTROLLERS, NOTIFICATIONS,
                              device_facts, load as load_settings, save as save_settings)
from android_processes import media_destinations, shared_folder
import android_playtime
from android_sessions import session_log

ACTIVE = ("preparing", "starting", "running", "stopping")
LAUNCHABLE = ("managed_activity", "native_activity")


REQUEST_LIMIT = 1 << 16      # bytes of one line to an open library


def launcher_socket(state):
    identity = hashlib.sha256(os.fsencode(Path(state).resolve())).hexdigest()[:24]
    return Path(tempfile.gettempdir()) / f"asgard-launcher-{os.getuid()}-{identity}.sock"


def activate_existing(state, files=()):
    """Bring an open library's window forward, and have it offer to install `files`. False when none is open."""
    request = b'install ' + json.dumps([str(path) for path in files]).encode() if files else b'activate'
    if len(request) >= REQUEST_LIMIT: raise ValueError('Too many files at once')
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(1)
            client.connect(str(launcher_socket(state)))
            _, uid, _ = struct.unpack('3i', client.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
            if uid != os.getuid(): raise PermissionError('Foreign Asgard launcher')
            client.sendall(request + b'\n')
            answer = client.makefile('rb').readline(16) == b'ok\n'
    except (FileNotFoundError, ConnectionRefusedError):
        return False
    if files and not answer: raise ValueError('The open Asgard window is from an older version. Close it and try again.')
    return answer


def activate_launcher(state):
    if activate_existing(state): return
    process = subprocess.Popen([sys.executable, str(ROOT / 'Scripts/Android/asgard.py'),
                                '--state-root', str(Path(state).resolve()), 'launcher'],
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL, start_new_session=True)
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            if activate_existing(state): return
        except socket.timeout:
            pass
        if process.poll() is not None:
            raise RuntimeError('Asgard launcher could not open')
        time.sleep(.05)
    raise RuntimeError('Asgard launcher did not become ready')
STATES = {"preparing": "Starting", "starting": "Starting", "running": "Running", "stopping": "Stopping",
          "stopped": "Stopped", "exited": "Exited normally", "closed": "Closed normally",
          "failed": "Failed", "timed_out": "Timed out", "interrupted": "Ended unexpectedly",
          "invalid": "Install is damaged"}
# First match wins: a Chartboost line about missing Play services counts once.
SIGNATURES = (
    # The host window did not open (WindowBackend.cpp's fail() and Surface.cpp's open_host_window).
    ("window", "Host window could not be opened", re.compile(
        r"\[android\] (?:SDL3 (?:video initialization|window creation|window properties) failed|window backend \S+ open failed)")),
    ("crash", "Emulator caught a guest crash", re.compile(r"^\[crash\] ")),
    ("signal", "Native crash (Fatal signal)", re.compile(r"Fatal signal \d+")),
    ("java", "Java crash (FATAL EXCEPTION)", re.compile(r"FATAL EXCEPTION")),
    ("anr", "App not responding (ANR)", re.compile(r"\bANR in ")),
    ("play", "Google Play services unavailable", re.compile(r"GooglePlayServicesNotAvailableException")),
    # Play's app protection (pairip) asks the Play Store app to confirm the install, then quits when it cannot.
    ("license", "Google Play licence check failed", re.compile(r"\sE LicenseClient\s*: Error while checking license")),
    ("ads", "Ad SDK errors", re.compile(
        r"\sE (AppLovinSdk|LevelPlaySDK|IronSource\w*|UnityAds|\[ChartboostMonetization\]|Vungle\w*"
        r"|Ads|AdMob\w*|Mintegral\w*|InMobi\w*|Pangle\w*|Fyber\w*|Liftoff\w*)\s*:")),
)
LOGCAT = re.compile(r"^\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+\d+\s+\d+\s+[VDIWEF]\s+")


def time_played(app, now=None):
    """How long an app ran in all, for its card; empty for one that never did (or too short to say). Counts while the app is in
    front, as "Running for" does (tick_playing)."""
    seconds, session = app.get("played_seconds") or 0, app["session"]
    if seconds and session.get("state") == "running" and not session.get("background") and session.get("played_at"):
        seconds += (time.time() if now is None else now) - session["played_at"]
    return f"Ran for {android_playtime.span(seconds)} in total" if seconds >= 60 else ""


def card_state(app, pending=None):
    """Primary action, availability and badge for one library card."""
    state = app["session"].get("state", "stopped")
    if pending:
        return {"action": pending, "enabled": False, "badge": None,
                "text": "Starting…" if pending == "play" else "Stopping…"}
    if state in ACTIVE and app["session"].get("stop_requested"):   # it says so until it has ended, whoever asked
        return {"action": "stop", "enabled": False, "badge": "Starting" if state in ("preparing", "starting") else "Running",
                "text": "Stopping…"}
    if state in ("preparing", "starting"):
        return {"action": "stop", "enabled": True, "badge": "Starting", "text": "Stop"}
    if state == "running":
        if app["session"].get("background"):
            return {"action": "resume", "enabled": True, "badge": None, "text": "Return to app"}
        return {"action": "stop", "enabled": True, "badge": "Running", "text": "Stop"}
    if state == "stopping":
        return {"action": "stop", "enabled": False, "badge": "Running", "text": "Stopping…"}
    if app.get("error") or state == "invalid":
        return {"action": "play", "enabled": False, "badge": None, "text": "Open",
                "reason": "This install is damaged. Install the APK again."}
    if app.get("launcher") not in LAUNCHABLE:
        return {"action": "play", "enabled": False, "badge": None, "text": "Open",
                "reason": "This APK has no launchable Activity."}
    return {"action": "play", "enabled": True, "badge": None, "text": "Open"}


def launch_request(app, trace=False):
    """CLI arguments for one Open click; the saved per-app settings are applied by the command."""
    args = ["start", app["package"]]
    # Call tracing follows ART methods, so NativeActivity apps launch without it.
    if trace and app.get("launcher") == "managed_activity": args += ["--trace-apk", "calls"]
    return args


INSTALLABLE = (".apk", ".apkm", ".apks", ".xapk", ".obb")
SORTS = (("name", "Name"), ("played", "Recently opened"))
FAILED = ("failed", "timed_out", "interrupted")
MIN_CARD, MAX_CARD, GAP = 208, 280, 18
GUTTER = 10  # between the cards and the scrollbar
# The gamepad layout: type for arm's length, the focused app large over one row of tiles, no controls that need a mouse or a
# keyboard. A tile's side is a share of the window's height, within limits; the focused tile is larger by TILE_FOCUS, and the
# row fades out over TILE_FADE of a side where it goes on.
BIG_FONT, TILE_SHARE, TILE_LIMITS, TILE_FOCUS, TILE_GAP, TILE_FADE = 1.3, .16, (84, 200), 1.3, 26, .75
# Its general type (hints, menus, settings page, clock) is BIG_FONT times the desktop's, and on a larger window this share of
# its height in pixels, held by a share of the width, so the hints still fit, and by a limit.
TYPE_SHARE, TYPE_WIDTH_SHARE, TYPE_LIMIT = .02, .0125, 24


def installable(paths):
    """The existing package files among chosen or dropped paths."""
    return [str(path) for path in paths if Path(path).suffix.lower() in INSTALLABLE and Path(path).is_file()]


def is_data_file(path):
    """An expansion file (OBB): data for a game, not an app."""
    return Path(path).suffix.lower() == ".obb"


def sort_apps(apps, mode):
    name = lambda app: (app["label"].casefold(), app["package"])
    if mode == "played":
        return sorted(apps, key=lambda app: (-(app["session"].get("started_at") or 0), *name(app)))
    return sorted(apps, key=name)


def grid_metrics(width, minimum=MIN_CARD, maximum=MAX_CARD):
    """Columns and card width that fill `width`: cards stretch between `minimum` and `maximum`."""
    columns = max(1, (width + GAP) // (minimum + GAP))
    return columns, min(maximum, (width - (columns - 1) * GAP) // columns)


def stored_size(size):
    """How much translated code an app has stored, in words."""
    if not size: return "Nothing saved yet"
    return f"{size / (1 << 30):.1f} GiB" if size >= 1 << 30 else f"{max(1, round(size / (1 << 20)))} MiB"


def poll_wait(minimized, active, busy):
    """Seconds between library refreshes; None while the window is minimized."""
    if minimized: return None
    return 1.5 if active or busy else 10.0


def activity_line(app, now=None):
    """Second line of a card, and of the console's hero: the latest session in a few words, and whether it needs attention.
    A running session's time is in seconds, which the library counts (tick_playing), and stands still in the background."""
    now = time.time() if now is None else now
    session = app["session"]; state = session.get("state", "stopped"); started = session.get("started_at")
    if state == "running" and session.get("background") and not session.get("stop_requested"): return "In the background", ""
    if state == "running" and started and not session.get("stop_requested"):
        played, asked = session.get("played_seconds"), session.get("played_at")
        # A session started by an older version does not say how long it was in front.
        return "Running for " + playing_span(now - started if played is None or asked is None else played + now - asked), ""
    if state in ACTIVE: return STATES["stopping" if session.get("stop_requested") else state], ""
    if state in FAILED + ("exited",) and (ending := session_ending(session)): return ending[0], "problem"
    if started: return "Opened " + clock(started, now), ""
    return "Not opened yet", ""


# A card's compatibility pill for each status in compatibility.json: label, glyph and theme tone. An app with no entry (or a
# status this launcher does not know) is untested, shown as Unknown.
COMPAT_BADGES = {"playable": ("Playable", "check", "good"), "works": ("Works", "check", "good"), "flaky": ("Flaky", "warn", "warn"),
                 "blocked": ("Blocked", "block", "danger"),
                 "starts": ("Starts", "info", "muted"), "untested": ("Unknown", "question", "muted")}


def compat_lines(entry):
    """All that is recorded about how an app runs: the test's result, then its tips."""
    return [entry.get("evidence") or "No test is recorded for this app.", *("• " + note for note in entry.get("notes", []))]


def compat_badge(entry):
    """Label, glyph, tone and tooltip of a card's compatibility pill, from the app's compatibility.json entry."""
    status = entry.get("status")
    label, icon, tone = COMPAT_BADGES.get(status if status in COMPAT_BADGES else "untested")
    tip = "\n".join(textwrap.fill(line, 80) for line in compat_lines(entry))      # Qt doesn't wrap a plain tooltip
    return {"label": label, "glyph": icon, "tone": tone, "tip": tip}


# The statuses a tile draws an icon for, with the same glyph and tone its pill uses; an app without a recorded status keeps
# a clean tile, since most apps have none.
COMPAT_TILE_STATUSES = ("playable", "works", "flaky", "blocked", "starts")


def compat_mark(entry):
    """A tile's compatibility icon: the pill's glyph, its theme tone and the status word, or None when nothing is recorded."""
    status = entry.get("status")
    if status not in COMPAT_TILE_STATUSES: return None
    label, glyph_name, tone = COMPAT_BADGES[status]
    return glyph_name, tone, label


TILE_COLORS = ("#d4574e", "#d9822b", "#b8962e", "#3f9e57", "#2f9d95", "#3a85c8", "#6b63d1", "#a95bc4", "#cc5a8d", "#6d7b8a")


def tile_color(label):
    """A stable color per app, for the tile of an app without an icon."""
    return TILE_COLORS[int(hashlib.sha256(label.encode()).hexdigest()[:4], 16) % len(TILE_COLORS)]


def opaque_bounds(image):
    """(x, y, width, height) of an icon's visible pixels, or None without an alpha channel or pixels."""
    from qt_binding import image_bytes
    from qt_binding.QtGui import QImage
    if not image.hasAlphaChannel(): return None
    alpha = image.convertToFormat(QImage.Format.Format_Alpha8)
    width, height, stride = alpha.width(), alpha.height(), alpha.bytesPerLine()
    data = image_bytes(alpha, stride * height)
    table = bytes(0 if value <= 16 else 255 for value in range(256))
    top = bottom = None; left, right = width, 0
    for y in range(height):
        row = data[y * stride:y * stride + width].translate(table)
        trimmed = row.lstrip(b"\0")
        if not trimmed: continue
        top = y if top is None else top; bottom = y
        left = min(left, width - len(trimmed)); right = max(right, len(row.rstrip(b"\0")))
    return None if top is None else (left, top, right - left, bottom - top + 1)


# asgard.ensure_broker's answers when the Binder broker still runs from before an update. It ends with the last app that uses it.
OLDER_BROKER = re.compile(r"Asgard broker (?:was started by an older build|is older than this emulator)")


def short_error(output, fallback="The command failed"):
    lines = [x.strip() for x in output.splitlines() if x.strip()]
    if not lines: return fallback
    text = re.sub(r"^(?:Android package|Asgard): ", "", lines[-1])
    return text if len(text) <= 300 else text[:299] + "…"


def json_output(output):
    """The value a command printed as JSON, and the text before it. The launcher reads stdout and stderr together, so a
    warning Asgard prints first (a build that does not match the emulator) arrives ahead of the JSON."""
    lines = output.splitlines(keepends=True)
    for i, line in enumerate(lines):
        if line.lstrip()[:1] in ("[", "{"):
            return json.loads("".join(lines[i:])), "".join(lines[:i]).strip()
    raise ValueError(short_error(output, "The command printed nothing"))


log = logging.getLogger("asgard.launcher")
log.addHandler(logging.NullHandler())   # silent until start_log gives it a file
ROUTINE = {"list", "status", "refresh-icons"}   # polled or housekeeping: logged only when they fail


def command_label(args):
    """An asgard command for the log: its verb and arguments, without account names or file paths."""
    if args[:1] == ["google"]: return " ".join(args[:2])
    if args[:1] == ["install"] and len(args) > 1: return "install " + Path(args[1]).name
    return " ".join(args)


def start_log(directory, application):
    """<state>/.asgard/launcher.log: what the launcher ran, every notice it showed and how it ended, next to broker.log.
    The last run's log is kept as launcher.log.1 once the file passes 512 KiB; a fatal signal (Qt aborts on an exception in
    a slot) also writes the Python traceback there. A log that cannot be written never stops the launcher."""
    path = directory / "launcher.log"
    try:
        if path.exists() and path.stat().st_size > 512 * 1024: os.replace(path, path.with_name(path.name + ".1"))
        handler = logging.FileHandler(path, encoding="utf-8")
    except OSError: return
    handler.setFormatter(logging.Formatter("%(asctime)s %(levelname)s %(message)s"))
    log.addHandler(handler); log.setLevel(logging.INFO); log.propagate = False
    faulthandler.enable(handler.stream)
    log.info("launcher started: pid %d, python %s, Qt platform %s, state %s",
             os.getpid(), sys.version.split()[0], application.platformName(), directory.parent)


# Desktops that keep the clock format apart from the locale: (schema, key, value meaning 12-hour).
DESKTOP_CLOCKS = {"gnome": ("org.gnome.desktop.interface", "clock-format", "'12h'"),
                  "unity": ("org.gnome.desktop.interface", "clock-format", "'12h'"),
                  "budgie": ("org.gnome.desktop.interface", "clock-format", "'12h'"),
                  "cinnamon": ("org.cinnamon.desktop.interface", "clock-use-24h", "false")}


def desktop_clock():
    """True or False from the desktop's own clock setting, None where it has none or will not say."""
    names = os.environ.get("XDG_CURRENT_DESKTOP", "").lower().split(":")
    for name in names:
        name = name.removeprefix("x-")
        if name in DESKTOP_CLOCKS:
            schema, key, twelve = DESKTOP_CLOCKS[name]
            try:
                result = subprocess.run(["gsettings", "get", schema, key], capture_output=True, text=True, timeout=2)
            except (OSError, subprocess.SubprocessError):
                return None
            return result.stdout.strip() == twelve if result.returncode == 0 and result.stdout.strip() else None
    return None


def locale_clock():
    """(12-hour?, AM text, PM text) for the user's time locale. Qt's own locale data comes first: nl_langinfo needs the
    locale generated on glibc, and musl reports 24-hour for every locale."""
    try:
        from qt_binding.QtCore import QLocale
        system = QLocale.system()
        # Quoted text is literal: "H:mm 'Uhr'" is not a day period.
        pattern = re.sub(r"'[^']*'", "", system.timeFormat(QLocale.FormatType.ShortFormat))
        return "a" in pattern.lower(), system.amText(), system.pmText()
    except ImportError:
        pass
    import locale
    saved = locale.setlocale(locale.LC_TIME)
    try:
        locale.setlocale(locale.LC_TIME, "")
        return (bool(re.search(r"%[Irl]", locale.nl_langinfo(locale.T_FMT))),
                locale.nl_langinfo(locale.AM_STR), locale.nl_langinfo(locale.PM_STR))
    except (locale.Error, AttributeError):
        return False, "", ""
    finally:
        locale.setlocale(locale.LC_TIME, saved)


CLOCK_STYLE = None


def clock_style():
    global CLOCK_STYLE
    if CLOCK_STYLE is None:
        twelve, am, pm = locale_clock()
        chosen = desktop_clock()
        CLOCK_STYLE = (twelve if chosen is None else chosen, am or "AM", pm or "PM")
    return CLOCK_STYLE


def time_of_day(moment):
    """The time as the user reads it: 4:26 PM or 16:26."""
    twelve, am, pm = clock_style()
    if not twelve:
        return time.strftime("%H:%M", moment)
    return f"{moment.tm_hour % 12 or 12}:{moment.tm_min:02d} {am if moment.tm_hour < 12 else pm}"


def clock(stamp, now):
    moment, today = time.localtime(stamp), time.localtime(now)
    day = (time.strftime("Today", moment) if moment[:3] == today[:3] else
           "Yesterday" if time.localtime(now - 86400)[:3] == moment[:3] else
           time.strftime("%b %d" if moment.tm_year == today.tm_year else "%b %d, %Y", moment))
    return day + " " + time_of_day(moment)


def span(seconds):
    seconds = max(0, int(seconds))
    if seconds < 60: return f"{seconds} s"
    if seconds < 3600: return f"{seconds // 60} min"
    return f"{seconds // 3600} h {seconds % 3600 // 60} min"


def playing_span(seconds):
    """A running session's time as a clock reads it: 12:34, or 1:02:03 past an hour (seconds, so it can count live)."""
    seconds = max(0, int(seconds))
    if seconds < 3600: return f"{seconds // 60}:{seconds % 60:02d}"
    return f"{seconds // 3600}:{seconds % 3600 // 60:02d}:{seconds % 60:02d}"


def describe_session(session, now=None):
    """Plain-language outcome, start time and duration of the latest session."""
    now = time.time() if now is None else now
    state = session.get("state", "stopped")
    outcome = STATES.get(state, state.replace("_", " ").capitalize())
    ending = session_ending(session) if state in FAILED + ("exited",) else None
    advice = ending[1] if ending else None
    if ending: outcome = ending[0]
    elif state == "failed": outcome = "The app closed itself"
    elif state == "timed_out": advice = "A time limit set for this session ended it. That isn't a problem with the app."
    started, ended = session.get("started_at"), session.get("ended_at")
    when = clock(started, now) if started else None
    duration = span((ended or now) - started) if started and (ended or state in ACTIVE) else None
    return {"outcome": outcome, "when": when, "duration": duration, "error": session.get("error"), "advice": advice}


def drawer_stamp(session, log_info, developer=False, now=None):
    # Elapsed time must advance even when preparation hasn't produced new output.
    clock = int((time.time() if now is None else now) // 5) if session.get("state") in ACTIVE else None
    return (session.get("session_id"), session.get("state"), session.get("phase"), session_log(session),
            log_info and log_info.st_size, clock, developer)


def log_findings(lines):
    """Count known problem signatures; keep the first example of each."""
    found = {}
    for line in lines:
        for key, title, pattern in SIGNATURES:
            match = pattern.search(line)
            if not match: continue
            entry = found.setdefault(key, {"key": key, "title": title, "count": 0, "example": None, "sources": []})
            entry["count"] += 1
            if entry["example"] is None:
                text = LOGCAT.sub("", line.strip())
                entry["example"] = text if len(text) <= 160 else text[:159] + "…"
            if key == "ads" and match[1] not in entry["sources"]: entry["sources"].append(match[1])
            break
    return [found[key] for key, _, _ in SIGNATURES if key in found]


def read_log(path, limit=16 * 1024 * 1024):
    """The lines of a session's log, or of its end when it is very long."""
    with Path(path).open("rb") as stream:
        size = stream.seek(0, 2)
        stream.seek(max(0, size - limit))
        if size > limit: stream.readline()
        return stream.read().decode(errors="replace").splitlines()


def read_findings(path):
    lines = read_log(path)
    findings, crash = log_findings(lines), android_crash.finding(lines)
    return [crash] + [item for item in findings if item["key"] != "java"] if crash else findings


NATIVE_ADVICE = ("The app's native code, or Bifrost running it, hit a fault. Try again; if it keeps happening, copy the report and "
                 "send it in.")
FAULTS = {128 + number for number in (signal.SIGILL, signal.SIGABRT, signal.SIGBUS, signal.SIGFPE, signal.SIGSEGV)}
# Which findings can explain a run ending, in order, with what the card says and what to try. Ad and Play services
# errors are not here: games usually keep running through them.
CAUSES = (
    ("window", "Couldn't open a window", None),     # its advice depends on the log line: window_advice
    ("crash", "Crashed in native code", NATIVE_ADVICE),
    ("signal", "Crashed in native code", NATIVE_ADVICE),
    # Which one is in the report (android_crash.finding), not here: the person can't do anything with it.
    ("missing", "Not supported yet", "The app needed something Bifrost can't do yet, so it closed. Trying again won't help. Copy the report and "
     "send it in, so it can be added."),
    ("java", "Crashed in Java code", "The app hit an error it didn't handle. Try again; if it keeps happening, copy the report and send it in."),
    ("anr", "Stopped responding", "The app stopped responding and was ended. Try again; slow first launches can do this."),
    ("license", "Play licence check failed",
     "This app asks the Google Play Store to confirm it was installed from Play. Bifrost has no Play Store, so the check "
     "fails and the app quits. Bifrost does not fake the answer, so this app cannot run here."),
)
def window_advice(example):
    """What to try when the host window did not open, from the first log line that said so."""
    example = example or ""
    if "(-38)" in example:       # -ENOSYS: no SDL3 in this build, or its library could not be loaded
        # An installed tree has no sources to build in, and the installer AppImage is supposed to carry its own SDL3.
        if android_paths.installed():
            return ("Bifrost found no window library (SDL3) for this install. The installer AppImage carries its own copy, "
                    "so run it again and choose Update; if Asgard came from a source checkout, run "
                    "python3 Tools/Fetch/fetch-sdl3.py there and install it again.")
        return ("Bifrost found no window library (SDL3). Install your distribution's SDL3 package (libsdl3), or in a source "
                "checkout run: python3 Tools/Fetch/fetch-sdl3.py")
    if re.search(r"video device|display|wayland|x11|xcb|DISPLAY", example, re.I):
        return ("There was no desktop to open a window on. Start the library from a graphical session, not over SSH or on a "
                "text console.")
    return "The desktop would not give Bifrost a window. The log has the reason."


# Android apps often quit this way (Process.killProcess on themselves), and so does the crash handler, so causes come first.
SELF_KILL = re.compile(r"\s(\d+)\s+\d+\s+I Process\s*: Sending signal\. PID: \1 SIG: 9")


def explain_ending(session, findings=(), self_killed=False):
    """Why a run ended, for a person: (card line, what to try), or None when nothing went wrong."""
    state, code = session.get("state"), session.get("exit_code")
    if state == "timed_out": return None
    found = {item.get("key") for item in findings}
    if state == "exited":  # exit code 0: quitting is normal, so only a known deliberate quit gets a line
        return next(((line, advice) for key, line, advice in CAUSES if key == "license" and key in found), None)
    if state == "interrupted":
        return "Ended unexpectedly", "Asgard lost track of this session, for example after a restart or if it was killed. Try again."
    for key, line, advice in CAUSES:
        if key not in found: continue
        item = next(item for item in findings if item.get("key") == key)
        if advice is None: advice = window_advice(item.get("example"))
        return line, advice
    if session.get("error"): return "Couldn't start", "The app did not get as far as opening. Try again; the log shows why."
    if self_killed: return None
    if code == 137: return "Ended from outside", "Something outside the app ended it, such as low memory or another program. Try again."
    if code in FAULTS: return "Crashed in native code", NATIVE_ADVICE
    return "Last run failed", "The log shows no known cause. Try again; if it keeps happening, copy the report and send it in."


def crash_report(app, version):
    """The last run's report for the person to send (android_crash.report)."""
    session = app["session"]; described = describe_session(session)
    device = session.get("device")  # none from a run that ended before its device was settled, or of a Bifrost before 2.4.0
    return android_crash.report({**app, "version": app.get("version_name")}, described["outcome"], described["duration"],
                                session.get("exit_code"), read_log(session_log(session)), version,
                                device_facts(device) if isinstance(device, dict) else ())


def saved_folders(app):
    """(menu entry, folder) for each folder of ~/Bifrost that holds files this app saved."""
    found = {}
    for label in (app.get("label"), None):
        for kind, path in media_destinations(label, app["package"]).items():
            if path.is_dir(): found.setdefault("Open downloads" if kind == "Download" else "Open saved pictures", path)
    return [("Open saved files", *found.values())] if len(found) == 1 else sorted(found.items())


def license_folder(root=ROOT):
    """The license texts to show: those of everything the installer AppImage put beside this Asgard, or Bifrost's own."""
    folders = ([root.parent / "licenses"] if android_paths.installed() else []) + [root / "LICENSES"]
    return next((folder for folder in folders if folder.is_dir()), None)


def release_status(installed, newest, recent):
    """How the installed version compares with the newest release the last check found; empty before the first check. An old
    check still knows of a newer release, but not that there is none: `recent` says whether it can."""
    if newest and android_updates.newer(newest, installed): return f"{newest} is available."
    if not newest or not recent: return ""
    return "This is the newest release." if newest == installed else f"This is newer than the latest release, {newest}."


def about_text(version, status, color, binding, qt, bundled):
    """What the About page says, as rich text: the version large and in `color`, then how it compares with the newest release.
    `bundled`: this install also carries what the installer AppImage brings."""
    terms = "LGPL 3" if binding == "PySide6" else "GPL 3"
    title = f"<span style='font-size: xx-large; font-weight: 600; color: {color}'>{html.escape(version)}</span>"
    body = ("Bifrost runs Android apps and ARM64 Linux programs on your PC. Its own code is under the 0BSD license, so "
            "anyone may use it for anything.\n\nIt relies on other projects, which keep their own licenses: Android and "
            f"LineageOS, microG and SDL. This window is drawn by Qt {qt} through {binding} ({terms})."
            + (" Python, OpenJDK, e2fsprogs and binutils were installed with it." if bundled else ""))
    return "<qt>" + title + (f"<br>{html.escape(status)}" if status else "") + "<br><br>" + html.escape(body).replace("\n", "<br>") + "</qt>"


def quit_reason(log_path):
    """Why an app that exited with status 0 quit by itself, as one sentence, or None when it was an ordinary exit."""
    try: ending = explain_ending({"state": "exited", "exit_code": 0}, read_findings(log_path))
    except OSError: return None
    return f"{ending[0]}. {ending[1]}" if ending else None


UPDATE_INTERVAL, UPDATE_RETRY = 2 * 3600, 3600    # seconds between looks for a new release, and after one that failed
UPDATE_RECENT = 24 * 3600    # how long a look can say that there is no newer release
ENDINGS = {}  # (session, state, log size) -> explain_ending's result: a log is scanned once per ended run.


def session_ending(session):
    log = session_log(session)
    try: size = os.stat(log).st_size if log else None
    except OSError: size = None
    key = (session.get("session_id"), session.get("state"), size)
    if key not in ENDINGS:
        findings, killed = [], False
        if size is not None:
            try:
                findings = read_findings(log)
                with open(log, "rb") as stream:
                    stream.seek(max(0, size - 4096))
                    killed = bool(SELF_KILL.search(stream.read().decode(errors="replace")))
            except OSError: pass
        ENDINGS[key] = explain_ending(session, findings, killed)
    return ENDINGS[key]


_PAD_ROW = []


def pad_row_class():
    """The large row of the gamepad pages and sheets (made once; Qt is imported only when it is first needed)."""
    if _PAD_ROW: return _PAD_ROW[0]
    from qt_binding.QtCore import Qt, QTimer
    from qt_binding.QtWidgets import QFrame, QHBoxLayout, QLabel

    class PadRow(QFrame):
        """One row: its name and value. Left and Right change the value, A (Return or Space) toggles or steps on, or runs
        `open` where the row has one, and Up and Down move to the neighbouring row. A click does what A does; on the value of
        a row with `arrows` it steps back or on, by the side it lands on."""
        def __init__(self, title, value, step, enabled=None, tone="", changed=None, open=None, arrows=False):
            super().__init__()
            self.setObjectName("padrow"); self.setFocusPolicy(Qt.FocusPolicy.StrongFocus); self.setProperty("tone", tone)
            self.setCursor(Qt.CursorShape.PointingHandCursor); self.setAttribute(Qt.WidgetAttribute.WA_Hover, True)
            self.value, self.step, self.enabled, self.changed, self.open, self.arrows = value, step, enabled, changed, open, arrows
            row = QHBoxLayout(self); row.setContentsMargins(22, 14, 22, 14)
            self.name = QLabel(title); self.shown = QLabel(); self.shown.setObjectName("padvalue")
            self.shown.setAlignment(Qt.AlignmentFlag.AlignRight | Qt.AlignmentFlag.AlignVCenter)
            row.addWidget(self.name, 1); row.addWidget(self.shown)
            self.refresh()

        def refresh(self):
            if self.enabled: self.setEnabled(self.enabled())
            text = self.value() if self.value else ""
            self.shown.setText(text); self.shown.setProperty("on", text == "On")
            self.shown.style().unpolish(self.shown); self.shown.style().polish(self.shown)

        def act(self, direction=0):
            """Step back (-1) or on (1), or do what A does (0)."""
            if not self.isEnabled(): return
            if direction == 0 and self.open: self.open()
            elif self.step: self.step(direction or 1)
            if self.changed: self.changed()

        def press(self, direction=0):
            """act() once the event that asked for it is delivered: a question opened from inside a mouse release leaves this row
            holding the mouse. The timer goes with the row, should the row go first."""
            timer = QTimer(self); timer.setSingleShot(True)
            timer.timeout.connect(lambda: self.act(direction)); timer.timeout.connect(timer.deleteLater); timer.start(0)

        def keyPressEvent(self, event):
            key = event.key()
            if key == Qt.Key.Key_Left and self.step: self.act(-1)
            elif key == Qt.Key.Key_Right and self.step: self.act(1)
            elif key in (Qt.Key.Key_Return, Qt.Key.Key_Enter, Qt.Key.Key_Space) and self.step: self.act()
            elif key == Qt.Key.Key_Down: self.focusNextChild()
            elif key == Qt.Key.Key_Up: self.focusPreviousChild()
            else: super().keyPressEvent(event)

        def mousePressEvent(self, event):
            if event.button() == Qt.MouseButton.LeftButton: self.setFocus(); event.accept()
            else: super().mousePressEvent(event)

        def mouseReleaseEvent(self, event):
            at = event.position().toPoint()
            if event.button() != Qt.MouseButton.LeftButton or not self.rect().contains(at):
                super().mouseReleaseEvent(event); return
            event.accept()
            over_value = self.arrows and self.shown.geometry().contains(at)
            self.press(0 if not over_value else -1 if at.x() < self.shown.geometry().center().x() else 1)

    _PAD_ROW.append(PadRow)
    return PadRow


def clickable_label_class():
    """A label that runs `on_click` when it is clicked. A function, as Qt is only imported when a window opens."""
    from qt_binding.QtCore import Qt
    from qt_binding.QtWidgets import QLabel

    class ClickableLabel(QLabel):
        on_click = None
        def mouseReleaseEvent(self, event):
            if self.on_click and event.button() == Qt.MouseButton.LeftButton: self.on_click()
            else: super().mouseReleaseEvent(event)

    return ClickableLabel


def page_class():
    """The scrolling page of the app settings' tabs and of the library's menus. A function, as Qt is only imported when a window opens."""
    from qt_binding.QtCore import QSize, Qt
    from qt_binding.QtWidgets import QFrame, QScrollArea

    class Page(QScrollArea):
        """Content that scrolls when the screen is too short for it, and asks for its whole height when it isn't."""
        def __init__(self, content):
            super().__init__(); self.setWidgetResizable(True); self.setFrameShape(QFrame.Shape.NoFrame)
            self.setFocusPolicy(Qt.FocusPolicy.NoFocus); self.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
            self.setWidget(content); content.setAutoFillBackground(False); self.viewport().setAutoFillBackground(False)

        def sizeHint(self): return self.widget().sizeHint() + QSize(self.verticalScrollBar().sizeHint().width(), 0)

        def minimumSizeHint(self):
            return QSize(self.widget().minimumSizeHint().width() + self.verticalScrollBar().sizeHint().width(),
                         min(120, self.widget().sizeHint().height()))

    return Page


BENCHMARK_HELP = ("Press F9 in the game's window to start a recording, and again to end it. On a controller, hold Select and click the "
                  "right stick.")


def settings_dialog(window, app, settings):
    """Edit one persistent app profile; changes are staged until Save."""
    from qt_binding.QtCore import QSize, Qt, QTimer
    from qt_binding.QtGui import QIcon, QPalette
    from qt_binding.QtWidgets import (QAbstractItemView, QApplication, QCheckBox, QComboBox, QDialog, QDialogButtonBox, QFrame,
                                 QFormLayout, QHeaderView, QHBoxLayout, QLabel, QMenu, QPushButton, QScrollArea, QSizePolicy,
                                 QTableWidget, QTableWidgetItem, QTabWidget, QVBoxLayout, QWidget)
    import android_settings
    from android_package import API

    # The widgets show the app's built-in defaults under what is saved; only a change from what they showed is written, so a
    # default that later changes still reaches an app whose settings were never touched.
    saved = settings
    defaults = android_settings.app_defaults(app["package"])
    settings = {**defaults, **saved}
    PadRow, Page = pad_row_class(), page_class()

    class Choice(QComboBox):
        """The wheel scrolls the page, and never changes a setting that passes under the pointer."""
        def wheelEvent(self, event): event.ignore()

    class Properties(QTableWidget):
        """It takes the room the page has left; the usual height of an empty table would make the page scroll."""
        def sizeHint(self): return QSize(super().sizeHint().width(), self.minimumHeight())

    class Settings(QDialog):
        def __init__(self):
            # In the gamepad layout the page is drawn inside the library window (a child widget over a dimmed backdrop), not
            # as a window of its own: the pad steers the main window's widgets, and a separate window takes focus differently.
            if getattr(window, "big", False): super().__init__(window.centralWidget(), Qt.WindowType.SubWindow)   # QDialog adds Qt.Dialog to plain flags
            else: super().__init__(window)
            self.backdrop = None
            self.setWindowTitle(app["label"] + " settings")
            self.settings, self.removals = dict(saved), []
            layout = QVBoxLayout(self); layout.setContentsMargins(16, 14, 16, 14); layout.setSpacing(12)
            dim = lambda label: (label.setForegroundRole(QPalette.ColorRole.PlaceholderText), label)[1]
            intro = dim(QLabel("Saved for this app and shared with the command line. Changes apply the next time it starts."))
            intro.setWordWrap(True); layout.addWidget(intro)
            tabs = QTabWidget(); layout.addWidget(tabs, 1)
            general = QWidget(); page = QVBoxLayout(general); page.setContentsMargins(14, 14, 14, 14); page.setSpacing(12)
            form = QFormLayout(); page.addLayout(form); form.setVerticalSpacing(10); form.setHorizontalSpacing(14)
            form.setLabelAlignment(Qt.AlignmentFlag.AlignLeft | Qt.AlignmentFlag.AlignVCenter)
            form.setFieldGrowthPolicy(QFormLayout.FieldGrowthPolicy.FieldsStayAtSizeHint)
            self.window_mode = Choice()
            for name, text in WINDOW_MODES: self.window_mode.addItem(text, name)
            self.window_mode.setCurrentIndex(max(0, self.window_mode.findData(settings.get("window_mode", "resizable"))))
            self.window_mode.setToolTip("Resizable: the window's size becomes the app's, for an app that adapts to it. Keep the "
                                        "app's shape: the app gets a fixed panel of the shape it opened at, scaled to the window, "
                                        "for a game that draws wrongly in a window of another shape")
            self.frame_rate = Choice()
            for name, text in FRAME_RATES: self.frame_rate.addItem(text, name)
            self.frame_rate.setCurrentIndex(max(0, self.frame_rate.findData(settings.get("frame_rate", "display"))))
            self.frame_rate.setToolTip("How often the app's screen refreshes. Match the display: as fast as the monitor the window "
                                       "opens on (165 Hz on a 165 Hz monitor, up to 240), so a game that keeps up runs that fast. "
                                       "60 Hz: exact for a game capped at 60 or 30 FPS, and the fix for one that runs too fast or "
                                       "unevenly. A capped game on a monitor whose rate 60 doesn't divide into (144, 165, "
                                       "200 Hz) skips unevenly: about 55 FPS at 165 Hz, 27 for a 30 FPS game")
            window_row = QHBoxLayout(); window_row.setSpacing(8)  # one row, as Resolution below
            window_row.addWidget(self.window_mode); window_row.addWidget(QLabel("Frame rate")); window_row.addWidget(self.frame_rate)
            window_row.addStretch(1)
            form.addRow("Window", window_row)
            self.resolution = Choice()
            for name, text in RESOLUTIONS: self.resolution.addItem(text, name)
            self.resolution.setCurrentIndex(max(0, self.resolution.findData(settings.get("resolution", "window"))))
            self.resolution.setToolTip("The size the app draws at, as the short side in pixels (1080p is 1080x1920 or 1920x1080). "
                                       "The window scales it to its own size. Follow the window: the app draws at the size the "
                                       "window has when it starts, and a game that keeps that size looks soft once the window "
                                       "grows. Bigger is sharper and slower")
            self.rotation = Choice()
            for name, text in ROTATIONS: self.rotation.addItem(text, name)
            self.rotation.setCurrentIndex(max(0, self.rotation.findData(settings.get("rotation", "keep"))))
            self.rotation.setToolTip("For an app whose shape is fixed, when it turns between portrait and landscape. Keep the "
                                     "window: the app turns inside the window you have. Reshape the window: the window takes "
                                     "the app's new shape each time, and may reach past the edge of the screen")
            # One row: a 720-unit desktop (3440x1440 at 200%) then shows most of the page without scrolling.
            panel = QHBoxLayout(); panel.setSpacing(8)
            panel.addWidget(self.resolution); panel.addWidget(QLabel("Rotation")); panel.addWidget(self.rotation); panel.addStretch(1)
            form.addRow("Resolution", panel)
            self.controller = Choice()
            for name, text in CONTROLLERS: self.controller.addItem(text, name)
            self.controller.setCurrentIndex(max(0, self.controller.findData(settings.get("controller", "auto"))))
            self.controller.setToolTip("For an app that only takes touch. Auto: the pad stays a pad, and Start and Select held "
                                       "together turn a touch cursor on or off (left stick moves, A touches, X is a second "
                                       "finger). Gamepad only: never a cursor, and the game gets Start and Select, so a controller can't start a benchmark. Touch cursor "
                                       "always on: the cursor is there from the start")
            form.addRow("Controller", self.controller)
            self.back = Choice()
            for name, text in BACK_KEYS: self.back.addItem(text, name)
            self.back.setCurrentIndex(max(0, self.back.findData(settings.get("back_key", "escape"))))
            form.addRow("Back key", self.back)
            self.enter = Choice()
            for name, text in ENTER_KEYS: self.enter.addItem(text, name)
            self.enter.setCurrentIndex(max(0, self.enter.findData(settings.get("enter_key", "enter"))))
            form.addRow("Enter key", self.enter)
            self.wheel = Choice()
            for name, text in WHEELS: self.wheel.addItem(text, name)
            self.wheel.setCurrentIndex(max(0, self.wheel.findData(settings.get("wheel", "auto"))))
            self.wheel.setToolTip("Hold Ctrl for the other one: zoom where the wheel scrolls, scroll where it zooms. Drags one finger is for games whose lists ignore the wheel")
            form.addRow("Mouse wheel", self.wheel)
            self.stats = QCheckBox("Show FPS, load and temperatures while the app runs")
            self.stats.setChecked(settings.get("window_stats", False)); form.addRow("Window stats", self.stats)
            self.stats_mode = Choice()
            for name, text in STATS_MODES: self.stats_mode.addItem(text, name)
            self.stats_mode.setCurrentIndex(max(0, self.stats_mode.findData(settings.get("window_stats_mode", "normal"))))
            self.stats_mode.setEnabled(self.stats.isChecked()); self.stats.toggled.connect(self.stats_mode.setEnabled)
            form.addRow("Stats layout", self.stats_mode)
            self.network = Choice()
            for name, text in zip(NETWORKS, ("Follow this computer", "Offline")): self.network.addItem(text, name)
            self.network.setCurrentIndex(max(0, self.network.findData(settings.get("network", "auto"))))
            form.addRow("Network", self.network)
            self.clipboard = QCheckBox("Share the clipboard with the desktop")
            self.clipboard.setChecked(settings.get("clipboard", True))
            self.clipboard.setToolTip("Copy text or a picture on the desktop and paste it in the app, or the other way round, while the app's window "
                                      "has focus. A focused app can read what you last copied, passwords included")
            form.addRow("Clipboard", self.clipboard)
            self.background = QCheckBox("Keep running in the background")
            self.background.setChecked(settings.get("run_in_background", False))
            self.background.setToolTip("Off pauses the app while its window is minimised, on another virtual desktop or fully covered. On keeps "
                                       "the app and its sound going then: it uses as much power as when you see it, and a game "
                                       "keeps your screen on")
            form.addRow("Background", self.background)
            self.notifications = Choice()
            for name, text in NOTIFICATIONS: self.notifications.addItem(text, name)
            self.notifications.setCurrentIndex(max(0, self.notifications.findData(settings.get("notifications", "ask"))))
            self.notifications.setToolTip("Whether the app may post notifications. Ask puts Android's own question in the app's "
                                          "window when the app requests them, and saves your answer here")
            form.addRow("Notifications", self.notifications)
            import android_google
            self.google_default = android_google.holds_sign_in(window.state / app["package"] / "managed/rootfs")
            self.google = QCheckBox("Let this app use your Google account")
            self.google.setChecked(settings.get("google_account", self.google_default))
            self.google.setEnabled(app.get("launcher") == "managed_activity")
            self.google.setToolTip("The app can sign in with the account you added to Asgard, and can likely read the saved "
                                   "sign-in, so allow only apps you trust. Turning this off removes the sign-in from the "
                                   "app's folder")
            form.addRow("Google account", self.google)
            import android_desktop
            self.menu_default = android_desktop.default_on(window.state)
            self.menu = QCheckBox("Show a launcher for this app in the desktop's application menu")
            self.menu.setChecked(settings.get("menu_entry", self.menu_default)); form.addRow("Application menu", self.menu)
            directory = window.state / app["package"]
            folder = QPushButton("Open app folder")
            folder.setToolTip("The app environment: its files, data and logs")
            folder.clicked.connect(lambda: window.open_path(directory.resolve())); self.app_folder = folder
            files_row = QHBoxLayout(); files_row.setSpacing(8)  # the runtime beside it
            files_row.addWidget(folder); files_row.addWidget(dim(QLabel(f"Android API {API} · bundled runtime"))); files_row.addStretch(1)
            form.addRow("Files", files_row)
            page.addStretch(1)
            removal = QHBoxLayout(); removal.setSpacing(8)
            running = app["session"].get("state") in ACTIVE
            for text, command, tip, name in (
                    ("Clear data…", "clear-data", "Delete this app's saves and settings; the app stays installed", ""),
                    ("Uninstall…", "uninstall", "Remove this app with all of its data", "danger")):
                button = QPushButton(text); button.setObjectName(name)
                button.setToolTip("Stop the app first" if running else tip); button.setEnabled(not running)
                button.clicked.connect(lambda _, command=command: self.reject() if window.remove_app(app, command) else None)
                removal.addWidget(button); self.removals.append(button)
            removal.addStretch(); page.addLayout(removal)
            tabs.addTab(Page(general), "General")

            compatibility = QWidget(); compat = QVBoxLayout(compatibility); compat.setContentsMargins(14, 14, 14, 14); compat.setSpacing(10)
            report = getattr(window, "compat_report", lambda package: None)(app["package"])
            if report is not None: compat.addWidget(report); compat.addSpacing(6)
            policy = QFormLayout()
            speed = QFormLayout(); speed.setVerticalSpacing(10); speed.setHorizontalSpacing(14)
            self.graphics_api = Choice()
            for name, text in GRAPHICS_APIS: self.graphics_api.addItem(text, name)
            self.graphics_api.setCurrentIndex(max(0, self.graphics_api.findData(settings.get("graphics_api", "auto"))))
            self.graphics_api.setToolTip("Many games can draw with Vulkan or with OpenGL. Pick OpenGL only if a game looks wrong or crashes "
                                         "with Vulkan. A game made only for Vulkan won't start that way.")
            policy.addRow("Graphics", self.graphics_api)
            self.amd_etc2 = QCheckBox("Decode phone textures on the GPU")
            self.amd_etc2.setChecked(settings.get("amd_etc2", True))
            self.amd_etc2.setToolTip("Avoids stutter and crashes in games with textures in phone formats (ETC2, ASTC), which most PC graphics cards can't read. "
                                     "In OpenGL ES games on AMD cards it also leaves AMD out of the graphics card name, because some Unity "
                                     "games avoid ETC2 when they see it. "
                                     "Turn it off if textures look wrong.")
            policy.addRow("Phone textures", self.amd_etc2)
            self.phone = Choice()
            for name, text in PHONES: self.phone.addItem(text, name)
            self.phone.setCurrentIndex(max(0, self.phone.findData(settings.get("phone", "own"))))
            self.phone.setToolTip("Some games only turn on higher resolution or quality for phones they know. The game then sees this phone's "
                                  "name, chip and graphics chip. A device property or graphics card name you set yourself still counts. "
                                  "Online games may have rules against this, so use it at your own risk.")
            policy.addRow("Appear as", self.phone)
            self.gpu_name = Choice(); self.gpu_name.setEditable(True); self.gpu_name.setCompleter(None)
            self.gpu_name.setInsertPolicy(QComboBox.InsertPolicy.NoInsert)
            saved_name = settings.get("gpu_name", "")
            for name in dict.fromkeys(("", *GPU_NAMES, saved_name)): self.gpu_name.addItem(name)
            self.gpu_name.setCurrentIndex(self.gpu_name.findText(saved_name))
            self.phone.currentIndexChanged.connect(self.show_card); self.show_card()
            self.gpu_name.setToolTip("Some games only know phone graphics chips and draw a blurry picture on any other card. "
                                     "Pick or type the chip name the game should see. Leave it empty to show your own card. "
                                     "Online games may have rules against this, so use it at your own risk.")
            policy.addRow("Graphics card name", self.gpu_name)
            self.graphics_card = Choice()
            for name, text in GRAPHICS_CARDS: self.graphics_card.addItem(text, name)
            self.graphics_card.setCurrentIndex(max(0, self.graphics_card.findData(settings.get("graphics_card", "auto"))))
            self.graphics_card.setToolTip("For PCs with two graphics cards, like many laptops. Dedicated is usually faster, integrated "
                                          "saves battery. It changes nothing on a PC with one card.")
            speed.addRow("Graphics card", self.graphics_card)
            self.disk_cache = Choice()
            for name, text in JIT_DISK_CACHES: self.disk_cache.addItem(text, name)
            self.disk_cache.setCurrentIndex(max(0, self.disk_cache.findData(settings.get("jit_disk_cache", "default"))))
            self.disk_cache.setToolTip("Keep translated code between launches so later starts compile less. "
                                       "Default follows [jit] disk_cache in bifrost.toml, which is off unless you set it")
            speed.addRow("JIT disk cache", self.disk_cache)
            self.disk_cache_mb = Choice()
            for name, text in JIT_DISK_CACHE_SIZES: self.disk_cache_mb.addItem(text, name)
            self.disk_cache_mb.setCurrentIndex(max(0, self.disk_cache_mb.findData(settings.get("jit_disk_cache_mb", "default"))))
            self.disk_cache_mb.setToolTip("Most disk space this app's cache may use. "
                                          "Default follows [jit] disk_cache_mb in bifrost.toml, normally 1 GB. "
                                          "The limit for all apps is in the Library menu under Disk cache limit.")
            speed.addRow("JIT disk cache size", self.disk_cache_mb)
            stored = disk_cache_folder(os.environ, app["package"]); used = self.cache_used = disk_cache_used(stored)
            self.cache_folder = QPushButton("Open folder"); self.cache_folder.setEnabled(used > 0)
            self.cache_folder.setToolTip("This app's saved code. You can delete it while the app isn't running: the next start is only slower.")
            self.cache_folder.clicked.connect(lambda: window.open_path(stored))
            cache_row = QHBoxLayout(); cache_row.setSpacing(8)
            cache_row.addWidget(self.cache_folder); cache_row.addWidget(dim(QLabel(stored_size(used)))); cache_row.addStretch(1)
            speed.addRow("Cache folder", cache_row)
            self.carry = Choice()
            for name, text in JIT_CARRIES: self.carry.addItem(text, name)
            self.carry.setCurrentIndex(max(0, self.carry.findData(settings.get("jit_carry", "default"))))
            self.carry.setToolTip("The JIT keeps guest registers in host registers across branches and between blocks. "
                                  "Faster code, but translating takes longer. Code loaded from the JIT disk cache gets it once it runs often. Default is on")
            speed.addRow("JIT Carry", self.carry)
            self.regions = Choice()
            for name, text in JIT_REGIONS: self.regions.addItem(text, name)
            self.regions.setCurrentIndex(max(0, self.regions.findData(settings.get("jit_regions", "default"))))
            self.regions.setToolTip("Translate busy code in longer pieces, straight through the functions it calls. This can shorten the "
                                    "pauses when a big game opens a menu. It's new and has run in few games: turn it off if a "
                                    "game crashes or gets slower. Needs JIT Carry. Default is off")
            speed.addRow("JIT regions", self.regions)
            self.quick_start = Choice()
            for name, text in JIT_QUICK_STARTS: self.quick_start.addItem(text, name)
            self.quick_start.setCurrentIndex(max(0, self.quick_start.findData(settings.get("jit_quick_start", "default"))))
            self.quick_start.setToolTip("Get new code running sooner, and improve it once it runs often. This can make a game load "
                                        "sooner. It doesn't change how it plays after that. Turn it off if a game crashes or gets slower. "
                                        "Needs JIT Carry. Default is on")
            speed.addRow("JIT quick start", self.quick_start)
            self.bionic_time = Choice()
            default = "Fast" if defaults.get("bionic_time") == "inverse-v1" else "Stock"
            self.bionic_time.addItem(f"App default ({default})", None)
            self.bionic_time.addItem("Stock", "stock")
            self.bionic_time.addItem("Fast (experimental)", "inverse-v1")
            self.bionic_time.setCurrentIndex(max(0, self.bionic_time.findData(saved.get("bionic_time"))))
            self.bionic_time.setToolTip("Fast uses an optional Android library. When unavailable, the app uses Stock. "
                                        "Check the session log for the actual choice.")
            policy.addRow("Time conversion", self.bionic_time)
            self.emulator = Choice()
            for text, value in (("Runtime default", None), ("Off", "0"), ("On", "1")):
                self.emulator.addItem(text, value)
            value = settings.get("property.ro.kernel.qemu")
            if value is not None and value not in ("0", "1"):
                self.emulator.addItem("Custom: " + (value or "(empty)"), value)
            self.emulator.setCurrentIndex(max(0, self.emulator.findData(value)))
            policy.addRow("Android emulator flag", self.emulator)
            compat.addLayout(policy)
            self.emulator.setToolTip("Android property: ro.kernel.qemu")
            note = dim(QLabel("Choose whether this app sees Android's emulator flag. Runtime default uses the bundled image's value."))
            note.setWordWrap(True); compat.addWidget(note)
            advanced = QLabel("Advanced device properties")
            compat.addWidget(advanced)
            self.properties = Properties(0, 2)
            self.properties.setHorizontalHeaderLabels(("Property", "Value"))
            self.properties.horizontalHeader().setSectionResizeMode(QHeaderView.ResizeMode.Stretch)
            self.properties.setSelectionBehavior(QAbstractItemView.SelectionBehavior.SelectRows)
            self.properties.setAccessibleName("Device property overrides")
            self.properties.setSizePolicy(QSizePolicy.Policy.Expanding, QSizePolicy.Policy.Expanding)
            self.properties.setMinimumHeight(110)
            for name, value in sorted(android_settings.properties(settings).items()):
                if name != "ro.kernel.qemu": self.add_property(name, value)
            compat.addWidget(self.properties)
            actions = QHBoxLayout()
            add = QPushButton("Add property"); add.clicked.connect(lambda: self.add_property())
            remove = QPushButton("Remove selected"); remove.clicked.connect(self.remove_properties)
            actions.addWidget(add); actions.addWidget(remove)
            # The apps that have a device of their own, each with what it says it is.
            self.copy_from = QPushButton("Copy from another app"); others = QMenu(self.copy_from); self.devices = []
            for other in getattr(window, "apps", ()):
                if other["package"] == app["package"]: continue
                profile = android_settings.load(window.state / other["package"])
                device = android_settings.properties(profile); device.pop("ro.kernel.qemu", None)
                card, phone = profile.get("gpu_name"), profile.get("phone", "own")
                if not device and not card and phone == "own": continue
                about = ", ".join(filter(None, (dict(PHONES)[phone].split(" (")[0] if phone != "own" else "",
                                                device.get("ro.product.model"), card))) or f"{len(device)} properties"
                self.devices.append((f"{other['label']} ({about})", device, card, phone))
                others.addAction(self.devices[-1][0].replace("&", "&&")).triggered.connect(
                    lambda _=False, device=device, card=card, phone=phone: self.copy_device(device, card, phone))
            self.copy_from.setMenu(others); self.copy_from.setEnabled(not others.isEmpty())
            self.copy_from.setToolTip("Use the phone, device properties and graphics card name of another app in place of this one's. "
                                      "Nothing changes until you save." if self.copy_from.isEnabled() else
                                      "No other app has a phone, device properties or a graphics card name")
            actions.addWidget(self.copy_from); actions.addStretch(); compat.addLayout(actions)
            hint = dim(QLabel("Remove an override to use the runtime default. Values may be empty. "
                              "Properties are preserved when the runtime is rebuilt; changing them may require rebuilding it."))
            hint.setWordWrap(True); compat.addWidget(hint)
            performance = QWidget(); fast = QVBoxLayout(performance); fast.setContentsMargins(14, 14, 14, 14); fast.setSpacing(12)
            fast.addLayout(speed)
            shared = dim(QLabel("The disk cache limit for all apps together is in the Library menu.")); shared.setWordWrap(True)
            fast.addWidget(shared); fast.addStretch()
            tabs.addTab(Page(performance), "Performance")
            tabs.addTab(Page(compatibility), "Compatibility")
            benchmarks = Page(self.benchmark_page(dim)); tabs.addTab(benchmarks, "Benchmarks")
            # Read when it is first looked at: every file holds all of its frames.
            tabs.currentChanged.connect(lambda index: self.load_benchmarks() if tabs.widget(index) is benchmarks and not self.benchmark.count() else None)
            self.choices = {"window_stats_mode": self.stats_mode, "back_key": self.back, "enter_key": self.enter, "wheel": self.wheel,
                            "jit_disk_cache": self.disk_cache, "jit_disk_cache_mb": self.disk_cache_mb, "jit_carry": self.carry, "jit_regions": self.regions,
                            "jit_quick_start": self.quick_start, "network": self.network,
                            "window_mode": self.window_mode, "resolution": self.resolution,
                            "rotation": self.rotation, "controller": self.controller, "frame_rate": self.frame_rate,
                            "notifications": self.notifications, "graphics_card": self.graphics_card, "graphics_api": self.graphics_api, "phone": self.phone}
            managed = app.get("launcher") == "managed_activity"
            if not managed:
                self.emulator.setEnabled(False); self.properties.setEnabled(False); self.bionic_time.setEnabled(False)
                self.graphics_api.setEnabled(False); self.phone.setEnabled(False)
                add.setEnabled(False); remove.setEnabled(False); self.copy_from.setEnabled(False)
                note.setText("Device property overrides apply to managed Android apps. This app uses the native Activity runtime.")

            self.error = QLabel(); self.error.setWordWrap(True); self.error.hide(); layout.addWidget(self.error)
            buttons = QDialogButtonBox(QDialogButtonBox.StandardButton.Save | QDialogButtonBox.StandardButton.Cancel)
            reset = buttons.addButton("Restore defaults", QDialogButtonBox.ButtonRole.ResetRole)
            reset.clicked.connect(self.reset_profile)
            # Desktop themes put clip-art on standard buttons, chosen when the box is built, before any stylesheet.
            for button in buttons.buttons(): button.setIcon(QIcon())
            buttons.accepted.connect(self.accept); buttons.rejected.connect(self.reject); layout.addWidget(buttons)
            self.initial = (self.stats.isChecked(), self.stats_mode.currentData(), self.back.currentData(),
                            self.enter.currentData(), self.wheel.currentData(), self.disk_cache.currentData(), self.disk_cache_mb.currentData(), self.carry.currentData(), self.regions.currentData(),
                            self.quick_start.currentData(), self.network.currentData(), self.window_mode.currentData(), self.resolution.currentData(),
                            self.rotation.currentData(), self.controller.currentData(), self.frame_rate.currentData(),
                            self.clipboard.isChecked(), self.background.isChecked(), self.notifications.currentData(), self.menu.isChecked(), self.google.isChecked(),
                            self.graphics_card.currentData(), self.graphics_api.currentData(), self.phone.currentData())
            # The gamepad page's rows draw their own focus; the desktop widgets get a ring.
            if getattr(window, "big", False): self.pad_page(intro, tabs, buttons, managed)
            else:
                android_gamepad.focus_ring(self)
                # Save stays the filled button. Qt would fill the one with the focus instead, and Return presses that one anyway.
                for button in self.findChildren(QPushButton): button.setAutoDefault(False)
                buttons.button(QDialogButtonBox.StandardButton.Save).setDefault(True)

        def benchmark_page(self, dim):
            """The app's recordings (android_benchmark): one chosen from a list, with its figures and what can be done with it."""
            page = QWidget(); column = QVBoxLayout(page); column.setContentsMargins(14, 14, 14, 14); column.setSpacing(12)
            how = dim(QLabel(BENCHMARK_HELP)); how.setWordWrap(True); column.addWidget(how)
            self.benchmark = Choice(); self.benchmark.setAccessibleName("Recording"); column.addWidget(self.benchmark)
            self.benchmark.currentIndexChanged.connect(self.show_benchmark)
            self.benchmark_text = QLabel(); self.benchmark_text.setWordWrap(True); column.addWidget(self.benchmark_text)
            self.benchmark_text.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            row = QHBoxLayout(); column.addLayout(row); column.addStretch()
            self.benchmark_copy = QPushButton("Copy results"); self.benchmark_copy.clicked.connect(self.copy_benchmark)
            self.benchmark_file = QPushButton("Show file"); self.benchmark_delete = QPushButton("Delete…")
            self.benchmark_file.clicked.connect(lambda: window.open_path(window.state / app["package"] / android_benchmark.FOLDER))
            self.benchmark_delete.clicked.connect(self.delete_benchmark)
            for button in (self.benchmark_copy, self.benchmark_file, self.benchmark_delete): row.addWidget(button)
            row.addStretch()
            return page

        def load_benchmarks(self):
            """Fill the list, the newest first, and last a comparison of the two latest versions. Each entry holds (its text, the text
            to copy, its file or None)."""
            found = android_benchmark.recordings(window.state / app["package"]); names = android_benchmark.versions(found)
            self.benchmark.clear()
            for r in reversed(found):
                self.benchmark.addItem(android_benchmark.title(r), ("\n".join(android_benchmark.brief(r)), android_benchmark.shareable(r), r["file"]))
            if len(names) > 1:
                sides = [[r for r in found if r["bifrost"] == name] for name in names[-2:]]
                text = "\n".join(android_benchmark.brief_comparison(*sides)); title = "Compare {} with {}".format(*names[-2:])
                self.benchmark.addItem(title, (text, f"{app['label']}, Bifrost {names[-2]} against {names[-1]}\n{text}", None))
            self.benchmark.setVisible(bool(found)); self.show_benchmark()

        def show_benchmark(self, *_):
            text, _, file = self.benchmark.currentData() or ("Nothing recorded yet.", "", None)
            self.benchmark_text.setText(text); self.benchmark_copy.setText("Copy results")
            self.benchmark_copy.setVisible(self.benchmark.count() > 0); self.benchmark_delete.setVisible(file is not None)
            self.benchmark_file.setVisible(self.benchmark.count() > 0 and not android_gamepad.in_game_mode())     # no file manager there

        def copy_benchmark(self):
            QApplication.clipboard().setText(self.benchmark.currentData()[1]); self.benchmark_copy.setText("Copied")

        def delete_benchmark(self):
            file = self.benchmark.currentData()[2]
            if window.delete_benchmark(self, self.benchmark.currentText(), file): self.load_benchmarks()

        def pad_page(self, intro, tabs, buttons, managed):
            """The gamepad layout of this dialog: one large row per setting over the same widgets, changed with the d-pad or a
            mouse, on tabs that the shoulder buttons switch. Only a name or value of the user's own is typed; the desktop widgets stay, hidden, as the model that saves."""
            for widget in (intro, tabs, buttons): widget.hide()
            # A panel inside the library window, which stays in view behind it, not a screen of its own.
            self.setObjectName("padsettings"); self.setAttribute(Qt.WidgetAttribute.WA_StyledBackground, True)
            self.resize(min(round(1000 * window.type_growth), round(window.width() * 0.82)), round(window.height() * 0.9))
            self.finished.connect(self.release)
            # The console's header, so this reads as the same screen: the app's art large, its name at console size and the
            # clock, over the same blurred art showing through the panel.
            header = QWidget(); head = QHBoxLayout(header); head.setContentsMargins(0, 0, 0, 6); head.setSpacing(16)
            badge = QLabel(); side = max(48, min(84, round(window.height() * .055)))
            badge.setPixmap(window.app_artwork(app, side)); badge.setFixedSize(side, side)
            heading = QLabel(app["label"]); font = heading.font(); font.setPointSizeF(font.pointSizeF() * 2)
            font.setBold(True); heading.setFont(font)
            head.addWidget(badge); head.addWidget(heading, 1)
            layout = self.layout(); layout.insertWidget(0, header)
            self.pad_rows = []
            changed = self.refresh_rows

            def choice(title, box, open=None):
                step = lambda d: box.setCurrentIndex((box.currentIndex() + d) % box.count())
                shown = lambda: box.currentText() or box.lineEdit().placeholderText()
                return PadRow(title, lambda: "‹   " + shown() + "   ›", step, box.isEnabled, changed=changed, open=open, arrows=True)

            def toggle(title, box):
                return PadRow(title, lambda: "On" if box.isChecked() else "Off", lambda d: box.toggle(), changed=changed)

            def action(title, run, enabled=None, tone=""):
                return PadRow(title, None, lambda d: run() if d > 0 else None, enabled, tone, changed)

            # The desktop's tabs, and one for what is done to the app.
            clear, uninstall = self.removals; tested = window.compat_status(app["package"])
            pages = {
                "General": [
                    choice("Window", self.window_mode), choice("Frame rate", self.frame_rate),
                    choice("Resolution", self.resolution), choice("Rotation", self.rotation), choice("Controller", self.controller),
                    choice("Back key", self.back), choice("Enter key", self.enter), choice("Mouse wheel", self.wheel),
                    toggle("Show FPS, load and temperatures", self.stats), choice("Stats layout", self.stats_mode),
                    choice("Network", self.network), toggle("Share the clipboard with the desktop", self.clipboard),
                    toggle("Keep running in the background", self.background),
                    choice("Notifications", self.notifications),
                    *([toggle("Let this app use your Google account", self.google)] if managed else []),
                    toggle("Show in the desktop's application menu", self.menu)],
                "Performance": [
                    choice("Graphics card", self.graphics_card),
                    choice("JIT disk cache", self.disk_cache), choice("JIT disk cache size", self.disk_cache_mb),
                    *([] if android_gamepad.in_game_mode() else      # Game Mode shows no file manager
                      [PadRow("Open JIT cache folder", lambda: stored_size(self.cache_used), lambda d: self.cache_folder.click() if d > 0 else None,
                              self.cache_folder.isEnabled)]),
                    choice("JIT Carry", self.carry), choice("JIT regions", self.regions), choice("JIT quick start", self.quick_start),
                    action("Benchmarks…", lambda: window.show_benchmarks(app))],
                "Compatibility": [
                    *([PadRow("How it runs", lambda: tested, lambda d: window.show_compat_report(app) if d > 0 else None)] if tested else []),
                    *([choice("Graphics", self.graphics_api)] if managed else []),
                    toggle("Decode phone textures on the GPU", self.amd_etc2),
                    *([choice("Appear as", self.phone)] if managed else []),
                    choice("Graphics card name", self.gpu_name, self.choose_card),
                    *([choice("Time conversion", self.bionic_time), choice("Android emulator flag", self.emulator)] if managed else [])],
                "App": [
                    *([] if android_gamepad.in_game_mode() else      # Game Mode shows no file manager
                      [action("Open app folder", self.app_folder.click)]),
                    action("Clear data…", clear.click, clear.isEnabled),
                    action("Uninstall…", uninstall.click, uninstall.isEnabled, "danger"),
                    action("Restore defaults", self.pad_menu)]}
            self.pad_tabs = {name: list(page) for name, page in pages.items()}       # what each one shows
            before = sum(len(pages[name]) for name in ("General", "Performance", "Compatibility"))
            rows = [*(row for page in pages.values() for row in page), action("Save", self.accept), action("Cancel", self.reject)]
            self.device_rows = None
            body = QWidget(); column = QVBoxLayout(body); column.setContentsMargins(0, 0, 14, 0); column.setSpacing(8)
            for row in rows: column.addWidget(row); self.pad_rows.append(row)
            column.addStretch()
            if managed:                      # the device properties, between the emulator flag and the actions
                self.device_rows = QWidget(); device = QVBoxLayout(self.device_rows); device.setContentsMargins(0, 0, 0, 0)
                device.setSpacing(8); column.insertWidget(before, self.device_rows)
                self.pad_tabs["Compatibility"].append(self.device_rows)
                self.fixed_rows = rows[:before], rows[before:]; self.show_properties()
            scroll = QScrollArea(); scroll.setWidgetResizable(True); scroll.setFrameShape(QFrame.Shape.NoFrame)
            scroll.setWidget(body); layout.insertWidget(1, scroll, 1)
            reader = getattr(window, "pad_reader", None)
            label = reader.label if reader else (lambda button, default: default)
            Hint = clickable_label_class()
            strip = QWidget(); line = QHBoxLayout(strip); line.setContentsMargins(4, 0, 4, 6); line.setSpacing(10)
            # What the pads themselves call the shoulder buttons.
            sides = ("L1", "R1") if label(android_gamepad.SOUTH, "A") == "Cross" or "Steam" in getattr(reader, "name", "") else ("LB", "RB")
            self.tab_labels = {name: Hint(name) for name in pages}
            for name, side, step in ((None, sides[0], -1), *((name, None, 0) for name in pages), (None, sides[1], 1)):
                part = Hint(side) if side else self.tab_labels[name]
                part.setObjectName("padkey" if side else "padtab"); part.setCursor(Qt.CursorShape.PointingHandCursor)
                part.on_click = (lambda step=step: self.next_tab(step)) if side else (lambda name=name: self.show_tab(name))
                line.addWidget(part)
            line.addStretch(); layout.insertWidget(1, strip)
            self.pad_scroll = scroll
            bar = QFrame(); bar.setObjectName("hints"); line = QHBoxLayout(bar); line.setContentsMargins(4, 10, 4, 0); line.setSpacing(8)
            # A click on a hint does what its button does, as in the library's own bar.
            for name, words, run in ((label(android_gamepad.SOUTH, "A"), "Change", self.press_row), ("Left / Right", "Adjust", None),
                                     (label(android_gamepad.NORTH, "Y"), "Restore defaults", self.pad_menu),
                                     (label(android_gamepad.EAST, "B"), "Cancel", self.reject), ("Start", "Save", self.accept)):
                key, text = Hint(name), Hint(words); key.setObjectName("padkey"); text.setForegroundRole(QPalette.ColorRole.PlaceholderText)
                key.on_click = text.on_click = run
                for part in (key, text) if run else (): part.setCursor(Qt.CursorShape.PointingHandCursor)
                line.addWidget(key); line.addWidget(text); line.addSpacing(16)
            line.addStretch(); layout.addWidget(bar)
            self.refresh_rows(); self.show_tab("General", focus=False); QTimer.singleShot(0, rows[0].setFocus)

        def show_tab(self, name, focus=True):
            self.pad_tab = name
            for other, page in self.pad_tabs.items():
                for row in page: row.setVisible(other == name)
                label = self.tab_labels[other]; label.setProperty("on", other == name)
                label.style().unpolish(label); label.style().polish(label)
            self.pad_scroll.verticalScrollBar().setValue(0)
            if focus: next(row for row in self.pad_rows if row.isVisibleTo(self) and row.isEnabled()).setFocus()

        def next_tab(self, step):
            names = list(self.pad_tabs); self.show_tab(names[(names.index(self.pad_tab) + step) % len(names)])

        def keyPressEvent(self, event):
            """Ctrl+Tab and Ctrl+Shift+Tab, which a pad's shoulder buttons press, as in the desktop's tabs."""
            if getattr(self, "pad_tabs", None) and event.key() in (Qt.Key.Key_Tab, Qt.Key.Key_Backtab) \
                    and event.modifiers() & Qt.KeyboardModifier.ControlModifier:
                self.next_tab(1 if event.key() == Qt.Key.Key_Tab else -1)
            else: super().keyPressEvent(event)

        def refresh_rows(self):
            for row in self.pad_rows: row.refresh()

        def press_row(self):
            """The hint for A: the row that has the focus."""
            row = next((row for row in self.pad_rows if row.hasFocus()), None)
            if row: row.press()

        def property_rows(self):
            """The device properties in the table, as (name, value)."""
            return [(self.properties.item(row, 0).text(), self.properties.item(row, 1).text()) for row in range(self.properties.rowCount())]

        def show_properties(self, focus=None):
            """The gamepad page's rows for the device properties: one each, then the ways to add some. The focus goes to the row
            of the property `focus`, or to the one that adds, when it is given."""
            layout, first, last = self.device_rows.layout(), *self.fixed_rows
            while layout.count(): old = layout.takeAt(0).widget(); old.hide(); old.deleteLater()
            labels, known = dict(DEVICE_PROPERTIES), {}
            for name, value in self.property_rows():
                title = f"{labels[name]} ({name})" if name in labels else name
                shown = value if len(value) <= 40 else value[:39] + "…"
                known[name] = PadRow(title, lambda shown=shown: shown or "(empty)", lambda d, name=name: self.open_property(name) if d > 0 else None)
            add = PadRow("Add a device property…", None, lambda d: self.add_a_property() if d > 0 else None)
            copy = [PadRow("Copy the device of another app…", None, lambda d: self.choose_device() if d > 0 else None)] if self.devices else []
            rows = [*known.values(), add, *copy]
            for row in rows: layout.addWidget(row)
            self.pad_rows = [*first, *rows, *last]
            for one, other in zip(self.pad_rows, self.pad_rows[1:]): QWidget.setTabOrder(one, other)      # Up and Down follow it
            if focus is not None: known.get(focus, add).setFocus()

        def ask(self, title, name, text, example, done, problem="", first=None):
            """Type a value (and with `first`, a name before it) in a sheet. `done` gets the texts; a ValueError it raises is shown and
            the sheet asks again."""
            fields = ([first] if first else []) + [(name, text, example)]
            def check(*texts):
                try: done(*(text.strip() for text in texts))
                except ValueError as error:
                    again = [(label, typed, hint) for (label, _, hint), typed in zip(fields, texts)]
                    self.ask(title, *again[-1], done, str(error), again[0] if first else None)
            keyboard = "On a Steam Deck, hold STEAM and press X for the keyboard." if android_gamepad.in_game_mode() or window.steamos else ""
            window.show_sheet(title, [("OK", check, True, ""), ("Back", None, True, "")], " ".join(filter(None, (problem, keyboard))), fields=fields)

        def set_property(self, name, value):
            key = android_settings.PROPERTY_PREFIX + name
            if not android_settings.property_name(key): raise ValueError("That isn't a property name. It looks like ro.product.model.")
            if name == "ro.kernel.qemu": raise ValueError("Use the Android emulator flag above for ro.kernel.qemu.")
            value = android_settings.parse(key, value)
            row = next((row for row, (other, _) in enumerate(self.property_rows()) if other == name), None)
            if row is None: self.add_property(name, value)
            else: self.properties.item(row, 1).setText(value)
            self.show_properties(name)

        def add_a_property(self):
            present = {name for name, _ in self.property_rows()}
            window.show_sheet("Add a device property", [
                *((f"{label} ({name})", lambda name=name, label=label: self.edit_property(name, label), True, "")
                  for name, label in DEVICE_PROPERTIES if name not in present),
                ("Another property…", lambda: self.ask("Add a device property", "Value", "", "", self.set_property,
                                                       first=("Name", "", "ro.product.model")), True, ""),
                ("Back", None, True, "")], "What the app is told about its phone. Online games may have rules against this.")

        def edit_property(self, name, title):
            value = dict(self.property_rows()).get(name, "")
            self.ask(title, "Value", value, "", lambda text: self.set_property(name, text))

        def open_property(self, name):
            title = dict(DEVICE_PROPERTIES).get(name, name)
            def remove():
                self.properties.removeRow([other for other, _ in self.property_rows()].index(name)); self.show_properties("")
            window.show_sheet(title, [("Change the value…", lambda: self.edit_property(name, title), True, ""),
                                      ("Remove", remove, True, "danger"), ("Back", None, True, "")])

        def choose_device(self):
            def use(*device): self.copy_device(*device); self.show_properties(""); self.refresh_rows()
            window.show_sheet("Copy the device of another app", [
                *((text, lambda device=device: use(*device), True, "") for text, *device in self.devices),
                ("Back", None, True, "")], "Its phone, device properties and graphics card name replace this app's.")

        def choose_card(self):
            def use(name):
                if name: android_settings.parse("gpu_name", name)
                if self.gpu_name.findText(name) < 0: self.gpu_name.addItem(name)
                self.gpu_name.setCurrentIndex(self.gpu_name.findText(name)); self.refresh_rows()
            names = [self.gpu_name.itemText(i) for i in range(self.gpu_name.count())]
            window.show_sheet("Graphics card name", [
                *((name or self.gpu_name.lineEdit().placeholderText(), lambda name=name: use(name), True, "") for name in names),
                ("Another name…", lambda: self.ask("Graphics card name", "Name", self.gpu_name.currentText(), "Adreno (TM) 750", use), True, ""),
                ("Back", None, True, "")], "Some games only know phone chips. Online games may have rules against this.")

        def showEvent(self, event):
            super().showEvent(event)
            if self.isWindow():
                # The page's whole height where the screen has it, else the page scrolls, so that Save and Cancel are always on
                # the screen. The title bar and the desktop's panel come off the screen by hand: Wayland tells Qt neither. Not
                # earlier: the stylesheet's padding counts from here on.
                self.resize(self.sizeHint().expandedTo(QSize(620, 500))
                            .boundedTo(self.screen().availableGeometry().size() - QSize(24, 90)))
            else:                            # the gamepad page: put it over a backdrop, in the middle of the library window
                if self.backdrop is None:
                    self.backdrop = QFrame(self.parentWidget()); self.backdrop.setObjectName("sheet"); self.backdrop.show()
                    window.sheet_widget = self; window.pages.setEnabled(False)
                self.reposition(); window.update_hints()

        def reposition(self):
            body = self.parentWidget()
            if self.backdrop is not None: self.backdrop.setGeometry(body.rect()); self.backdrop.raise_()
            self.raise_()
            self.move(max(0, (body.width() - self.width()) // 2), max(0, (body.height() - self.height()) // 2))

        def release(self, *_):
            """Take the backdrop away. Safe to repeat: QDialog emits `finished` on every accept() or reject()."""
            if self.backdrop is None: return
            self.backdrop.deleteLater(); self.backdrop = None
            if window.sheet_widget is self: window.sheet_widget = None
            window.pages.setEnabled(True); window.update_hints()
            QTimer.singleShot(0, window.focus_card)

        def pad_options(self):
            """Start: save."""
            self.accept()

        def pad_menu(self):
            """Y: restore the defaults (staged until Save, like the button)."""
            self.reset_profile()
            if self.device_rows is not None: self.show_properties()
            self.refresh_rows()

        def add_property(self, name="", value=""):
            row = self.properties.rowCount(); self.properties.insertRow(row)
            self.properties.setItem(row, 0, QTableWidgetItem(name))
            self.properties.setItem(row, 1, QTableWidgetItem(value))
            self.properties.setCurrentCell(row, 0)

        def show_card(self, *_):
            """What an empty graphics card name stands for: the chosen phone's chip, else the real card."""
            chip = android_settings.phone_device({"phone": self.phone.currentData()})[1]
            self.gpu_name.lineEdit().setPlaceholderText(f"{chip} (the phone's)" if chip else "Your own card")

        def copy_device(self, device, card, phone):
            """Show another app's device in place of this one's: a mix of two would be a phone that doesn't exist."""
            self.properties.setRowCount(0)
            for name, value in sorted(device.items()): self.add_property(name, value)
            self.properties.setCurrentCell(0, 0)
            self.gpu_name.setCurrentIndex(self.gpu_name.findText(card or "")); self.gpu_name.setEditText(card or "")
            self.phone.setCurrentIndex(max(0, self.phone.findData(phone)))

        def remove_properties(self):
            for row in sorted({i.row() for i in self.properties.selectedIndexes()}, reverse=True):
                self.properties.removeRow(row)

        def reset_profile(self):
            self.settings = {}
            self.stats.setChecked(False); self.stats_mode.setCurrentIndex(self.stats_mode.findData("normal"))
            self.back.setCurrentIndex(0); self.enter.setCurrentIndex(0); self.wheel.setCurrentIndex(0); self.disk_cache.setCurrentIndex(0)
            self.disk_cache_mb.setCurrentIndex(0); self.carry.setCurrentIndex(0); self.regions.setCurrentIndex(0); self.quick_start.setCurrentIndex(0); self.network.setCurrentIndex(0); self.window_mode.setCurrentIndex(0)
            self.resolution.setCurrentIndex(0); self.rotation.setCurrentIndex(0); self.controller.setCurrentIndex(0); self.frame_rate.setCurrentIndex(0)
            self.menu.setChecked(self.menu_default); self.clipboard.setChecked(True); self.background.setChecked(False); self.google.setChecked(self.google_default)
            self.notifications.setCurrentIndex(0); self.graphics_card.setCurrentIndex(0); self.graphics_api.setCurrentIndex(0); self.phone.setCurrentIndex(0)
            for key, value in defaults.items():   # the app's own defaults, not the global ones
                if key in self.choices: self.choices[key].setCurrentIndex(max(0, self.choices[key].findData(value)))
                elif key == "window_stats": self.stats.setChecked(value)
                elif key == "menu_entry": self.menu.setChecked(value)
                elif key == "clipboard": self.clipboard.setChecked(value)
                elif key == "run_in_background": self.background.setChecked(value)
                elif key == "google_account": self.google.setChecked(value)
            self.initial = (self.stats.isChecked(), self.stats_mode.currentData(), self.back.currentData(),
                            self.enter.currentData(), self.wheel.currentData(), self.disk_cache.currentData(), self.disk_cache_mb.currentData(), self.carry.currentData(), self.regions.currentData(),
                            self.quick_start.currentData(), self.network.currentData(), self.window_mode.currentData(), self.resolution.currentData(),
                            self.rotation.currentData(), self.controller.currentData(), self.frame_rate.currentData(),
                            self.clipboard.isChecked(), self.background.isChecked(), self.notifications.currentData(), self.menu.isChecked(), self.google.isChecked(),
                            self.graphics_card.currentData(), self.graphics_api.currentData(), self.phone.currentData())
            self.amd_etc2.setChecked(True); self.gpu_name.setCurrentIndex(0); self.gpu_name.setEditText("")
            self.bionic_time.setCurrentIndex(0)
            self.emulator.setCurrentIndex(0); self.properties.setRowCount(0); self.error.hide()

        def result_settings(self):
            result = {k: v for k, v in self.settings.items() if not android_settings.property_name(k)}
            for key, value, initial in zip(("window_stats", "window_stats_mode", "back_key", "enter_key", "wheel", "jit_disk_cache", "jit_disk_cache_mb", "jit_carry", "jit_regions",
                     "jit_quick_start", "network", "window_mode", "resolution", "rotation", "controller", "frame_rate", "clipboard", "run_in_background", "notifications",
                     "menu_entry", "google_account", "graphics_card", "graphics_api", "phone"),
                    (self.stats.isChecked(), self.stats_mode.currentData(), self.back.currentData(),
                     self.enter.currentData(), self.wheel.currentData(), self.disk_cache.currentData(), self.disk_cache_mb.currentData(), self.carry.currentData(), self.regions.currentData(),
                     self.quick_start.currentData(), self.network.currentData(), self.window_mode.currentData(), self.resolution.currentData(),
                     self.rotation.currentData(), self.controller.currentData(), self.frame_rate.currentData(),
                     self.clipboard.isChecked(), self.background.isChecked(), self.notifications.currentData(), self.menu.isChecked(), self.google.isChecked(),
                     self.graphics_card.currentData(), self.graphics_api.currentData(), self.phone.currentData()),
                    self.initial):
                if value != initial or key in result: result[key] = value
            if self.amd_etc2.isChecked(): result.pop("amd_etc2", None)
            else: result["amd_etc2"] = False
            value = self.gpu_name.currentText().strip()
            if value: result["gpu_name"] = android_settings.parse("gpu_name", value)
            else: result.pop("gpu_name", None)
            # Keep an explicit Stock override even when it currently matches the default.
            value = self.bionic_time.currentData()
            if value is None: result.pop("bionic_time", None)
            else: result["bionic_time"] = value
            value = self.emulator.currentData()
            if value is not None: result["property.ro.kernel.qemu"] = value
            for row in range(self.properties.rowCount()):
                name = self.properties.item(row, 0).text()
                value = self.properties.item(row, 1).text()
                if not name and not value: continue
                key = android_settings.PROPERTY_PREFIX + name
                if not android_settings.property_name(key): raise ValueError(f"Invalid property name in row {row + 1}")
                if name == "ro.kernel.qemu": raise ValueError("Use the Android emulator flag control above for ro.kernel.qemu")
                if key in result: raise ValueError("Duplicate property: " + name)
                result[key] = android_settings.parse(key, value)
            return result

        def accept(self):
            try: self.result_settings()
            except ValueError as error:
                self.error.setText(str(error)); self.error.show(); return
            super().accept()

    return Settings()


def build(state, application, settings=None, pads=None, *, emu=None):
    """The library window without its single-instance socket or event loop (show() adds both).

    `pads` is the gamepad backend (see android_gamepad): None opens SDL3's, False leaves gamepads out."""
    try:
        from qt_binding.QtCore import QEvent, QEventLoop, QFileSystemWatcher, QPoint, QPointF, QProcess, QProcessEnvironment, QRectF, QSettings, QSize, QTimer, Qt, QUrl
        from qt_binding.QtGui import (QActionGroup, QColor, QDesktopServices, QFont, QFontInfo, QIcon, QImage, QKeySequence,
                                 QLinearGradient, QPainter, QPainterPath, QPalette, QPixmap, QShortcut)
        from qt_binding.QtWidgets import (QAbstractButton, QCheckBox, QDialog, QFileDialog, QFrame, QGridLayout, QHBoxLayout, QLabel,
                                     QLineEdit, QListWidget, QMainWindow, QMenu, QMessageBox, QProgressBar, QPushButton,
                                     QScrollArea, QSizePolicy, QStackedWidget, QToolButton, QVBoxLayout, QWidget)
    except ImportError as error:
        raise ValueError("The desktop launcher requires PySide6 or PyQt6; the CLI works without it") from error
    application.setApplicationName("Asgard")
    application.setDesktopFileName("bifrost-asgard")      # its menu entry (Tools/AppImage/installer.py): Wayland takes the taskbar icon from there
    icon_size, spacing = 88, GAP
    base_font, base_palette = QFont(application.font()), QPalette(application.palette())

    def theme():
        """Colors for the current palette; the stylesheet and every glyph derive from them."""
        palette = application.palette()
        window, role = palette.color(QPalette.ColorRole.Window), QPalette.ColorRole
        dark = window.lightness() < 128
        accent = palette.color(role.Highlight)
        return {"dark": dark, "text": palette.color(role.WindowText), "muted": palette.color(role.PlaceholderText),
                "accent": accent, "accent_text": accent.lighter(130) if dark else accent.darker(140),
                "on_accent": palette.color(role.HighlightedText),
                "danger": QColor("#ff6b78" if dark else "#c0392b"), "good": QColor("#3ddc84" if dark else "#1e8e4e"),
                "warn": QColor("#f2a73b" if dark else "#b5650d")}

    def cinema_palette():
        """The gamepad layout's colors: light type on a dark ground whatever the desktop's theme, since the focused app's art
        is drawn darkened behind everything. The desktop's accent stays. Every role is opaque: the stylesheet names some."""
        role = QPalette.ColorRole
        palette = QPalette(QColor("#2a2f38"), QColor("#16191f"))
        for name, color in (("Window", "#16191f"), ("WindowText", "#f2f4f7"), ("Base", "#1e2229"), ("AlternateBase", "#232830"),
                            ("Text", "#f2f4f7"), ("Button", "#2a2f38"), ("ButtonText", "#f2f4f7"), ("Mid", "#454c57"),
                            ("PlaceholderText", "#a9b1bc"), ("ToolTipBase", "#232830"), ("ToolTipText", "#f2f4f7"),
                            ("HighlightedText", "#ffffff")):
            palette.setColor(getattr(role, name), QColor(color))
        palette.setColor(role.Highlight, application.palette().color(role.Highlight))
        for name in ("WindowText", "Text", "ButtonText"):
            palette.setColor(QPalette.ColorGroup.Disabled, getattr(role, name), QColor("#6c7480"))
        return palette

    def tint(color, alpha):
        return f"rgba({color.red()}, {color.green()}, {color.blue()}, {alpha})"

    def make_style(colors, big=False, growth=1):
        accent, danger, good, warn = colors["accent"], colors["danger"], colors["good"], colors["warn"]
        cap = round(24 * growth)     # a key cap's inside, as tall as the type in it needs
        return f"""
        QDialogButtonBox {{ dialogbuttonbox-buttons-have-icons: 0; }}
        QDialog QPushButton {{ background: transparent; border: 1px solid {tint(colors["text"], .28)}; border-radius: 9px;
            min-height: 32px; padding: 0 14px; }}
        QDialog[focusring="true"] QPushButton {{ outline: none; }}
        QDialog QPushButton:hover {{ background: palette(button); }}
        QDialog QPushButton:disabled {{ color: {colors["muted"].name()}; }}
        QDialog QPushButton:default {{ background: palette(highlight); color: palette(highlighted-text); border: none;
            font-weight: 600; }}
        QDialog QPushButton:default:hover {{ background: {accent.lighter(112).name()}; }}
        QDialog QPushButton#danger {{ color: {danger.name()}; border-color: {tint(danger, .45)}; }}
        QDialog QPushButton#danger:hover {{ background: {danger.darker(130).name()}; color: white; }}
        QDialog QPushButton#danger:disabled {{ color: {colors["muted"].name()}; border-color: {tint(colors["text"], .15)}; }}
        QTabWidget::pane {{ border: none; border-top: 1px solid {tint(colors["text"], .18)}; top: -1px; }}
        QTabWidget > QWidget > QWidget {{ background: transparent; }}
        QTabBar::tab {{ background: transparent; color: {colors["muted"].name()}; padding: 7px 14px;
            border-bottom: 2px solid transparent; }}
        QTabBar::tab:hover {{ color: {colors["text"].name()}; }}
        QTabBar::tab:selected {{ color: {colors["text"].name()}; border-bottom-color: palette(highlight); }}
        QScrollBar:vertical {{ background: transparent; width: 10px; margin: 0; }}
        QScrollBar::handle:vertical {{ background: palette(mid); border-radius: 4px; min-height: 36px; margin: 0 1px; }}
        QScrollBar::handle:vertical:hover {{ background: {colors["muted"].name()}; }}
        QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {{ height: 0; }}
        QScrollBar::add-page:vertical, QScrollBar::sub-page:vertical {{ background: transparent; }}
        QFrame#card {{ background: palette(base); border: 2px solid transparent; border-radius: 14px; }}
        QFrame#card:hover {{ border-color: palette(mid); }}
        QFrame#card:focus, QFrame#card[selected="true"] {{ border-color: palette(highlight); }}
        QFrame#card[selected="true"][away="true"] {{ border-color: transparent; }}
        QLabel#badge {{ background: palette(mid); color: white; border-radius: 9px; padding: 2px 10px; font-weight: 600; }}
        QLabel#badge[state="running"] {{ background: #1f9d55; }}
        QLabel#badge[state="starting"] {{ background: #d9730d; }}
        QLabel#line[tone="problem"] {{ color: {danger.name()}; }}
        QFrame#compat {{ border-radius: 9px; background: {tint(colors["text"], .09)}; }}
        QFrame#compat QLabel {{ background: transparent; font-weight: 600;
            color: {tint(colors["muted"], round(colors["muted"].alphaF(), 2))}; }}
        QFrame#compat[tone="good"] {{ background: {tint(good, .16)}; }}
        QFrame#compat[tone="good"] QLabel {{ color: {good.name()}; }}
        QFrame#compat[tone="warn"] {{ background: {tint(warn, .17)}; }}
        QFrame#compat[tone="warn"] QLabel {{ color: {warn.name()}; }}
        QFrame#compat[tone="danger"] {{ background: {tint(danger, .15)}; }}
        QFrame#compat[tone="danger"] QLabel {{ color: {danger.name()}; }}
        QFrame#compat[tone="accent"] {{ background: {tint(accent, .16)}; }}
        QFrame#compat[tone="accent"] QLabel {{ color: {colors["accent_text"].name()}; }}
        QPushButton#play {{ background: {tint(accent, .18)}; color: {colors["accent_text"].name()};
            border: none; border-radius: 9px; min-height: 34px; padding: 0 14px; font-weight: 600; }}
        QFrame#card QPushButton#play {{ padding: 0 4px; }}
        QPushButton#play:hover {{ background: palette(highlight); color: palette(highlighted-text); }}
        QPushButton#play[role="resume"] {{ background: {tint(good, .18)}; color: {good.name()}; }}
        QPushButton#play[role="resume"]:hover {{ background: {good.darker(125).name()}; color: white; }}
        QPushButton#play[role="stop"] {{ background: {tint(danger, .16)}; color: {danger.name()}; }}
        QPushButton#play[role="stop"]:hover {{ background: {danger.darker(130).name()}; color: white; }}
        QPushButton#play:disabled {{ background: palette(button); color: {colors["muted"].name()}; }}
        QPushButton#primary {{ background: palette(highlight); color: palette(highlighted-text); border: none;
            border-radius: 9px; min-height: 34px; padding: 0 16px; font-weight: 600; }}
        QPushButton#primary:hover {{ background: {accent.lighter(112).name()}; }}
        QPushButton#primary:disabled {{ background: palette(button); color: {colors["muted"].name()}; }}
        QPushButton#ghost, QPushButton#sort {{ background: transparent; border: 1px solid palette(mid); border-radius: 9px;
            min-height: 32px; padding: 0 12px; }}
        QPushButton#primary, QPushButton#ghost, QPushButton#sort, QLineEdit#search {{ max-height: 34px; }}
        QPushButton#ghost:hover, QPushButton#sort:hover {{ background: palette(button); }}
        QPushButton#ghost[news="true"] {{ background: {tint(accent, .18)}; border-color: palette(highlight);
            color: {colors["accent_text"].name()}; font-weight: 600; }}
        QPushButton#ghost[news="true"]:hover {{ background: palette(highlight); color: palette(highlighted-text); }}
        QPushButton#sort {{ padding-right: 30px; }}
        QPushButton#sort::menu-indicator {{ subcontrol-position: right center; right: 11px; }}
        QToolButton#tool {{ border: none; border-radius: 8px; padding: 6px; }}
        QToolButton#tool:hover {{ background: palette(button); }}
        QLineEdit#search {{ background: palette(base); border: 1px solid palette(mid); border-radius: 9px; padding: 0 10px;
            min-height: 32px; }}
        QLineEdit#search:focus {{ border-color: palette(highlight); }}
        QFrame#notice, QFrame#progress, QFrame#drawer, QFrame#developer {{
            background: palette(alternate-base); border: 1px solid palette(mid); border-radius: 10px; }}
        QFrame#drawer QScrollArea, QFrame#drawer QScrollArea > QWidget > QWidget {{ background: transparent; border: none; }}
        QFrame#notice QLabel, QFrame#progress QLabel, QFrame#drawer QLabel {{ background: transparent; }}
        QLabel#drop {{ background: palette(window); border: 2px dashed palette(highlight); border-radius: 16px;
            font-weight: 600; }}
        QFrame#sheet {{ background: rgba(0, 0, 0, 150); }}
        QFrame#sheetpanel {{ background: palette(window); border: 2px solid palette(mid); border-radius: 18px; }}
        QFrame#sheetpanel QLabel {{ background: transparent; }}
        QLineEdit#padfield {{ background: palette(base); border: 3px solid palette(mid); border-radius: 14px; padding: 10px 18px; }}
        QLineEdit#padfield:focus {{ border-color: palette(highlight); }}
        QFrame#padrow {{ background: palette(base); border: 3px solid transparent; border-radius: 14px; }}
        QFrame#padrow:hover:!focus {{ background: {tint(colors["text"], .10)}; }}
        QFrame#padrow:focus {{ background: {tint(accent, .18)}; border-color: palette(highlight); }}
        QFrame#padrow QLabel {{ background: transparent; }}
        QFrame#padrow:disabled QLabel {{ color: {colors["muted"].name()}; }}
        QFrame#padrow[tone="danger"] QLabel#padvalue, QFrame#padrow[tone="danger"] QLabel {{ color: {danger.name()}; }}
        QLabel#padvalue {{ color: {colors["accent_text"].name()}; font-weight: 600; }}
        QLabel#padvalue[on="true"] {{ color: {good.name()}; }}
        QDialog#padsettings {{ background: rgba(13, 16, 20, 192); border: 2px solid rgba(255, 255, 255, .16); border-radius: 18px; }}
        QLabel#padtab {{ border-radius: 12px; padding: 6px 16px; color: {colors["muted"].name()}; }}
        QLabel#padtab:hover {{ background: {tint(colors["text"], .10)}; }}
        QLabel#padtab[on="true"] {{ background: {tint(accent, .28)}; color: {colors["text"].name()}; font-weight: 600; }}
        QLabel#padkey {{ border: 2px solid {colors["muted"].name()}; border-radius: {cap // 2 + 2}px; min-height: {cap}px;
            max-height: {cap}px; min-width: {cap}px; padding: 0 7px; font-weight: 700; qproperty-alignment: AlignCenter; }}
        QFrame#hints {{ border: none; border-top: 1px solid {tint(colors["text"], .18)}; }}
        """ + (f"""
        QDialog QPushButton {{ min-height: 44px; }}
        QPushButton#primary, QPushButton#ghost {{ min-height: {round(34 * growth)}px; max-height: {round(34 * growth)}px; }}
        QPushButton#heroplay {{ background: #ffffff; color: #111418; border: 3px solid transparent; }}
        QPushButton#heroplay:hover {{ background: #dde2e8; }}
        QPushButton#heroplay:disabled {{ background: rgba(255, 255, 255, .35); color: rgba(17, 20, 24, .75); }}
        QPushButton#herosettings {{ background: rgba(255, 255, 255, .06); color: #ffffff; border: 3px solid rgba(255, 255, 255, .8); }}
        QPushButton#herosettings:hover {{ background: rgba(255, 255, 255, .16); }}
        QScrollArea#row, QScrollArea#row > QWidget, QScrollArea#row > QWidget > QWidget {{ background: transparent; border: none; }}
        QFrame#hints {{ border-top: none; }}
        """ if big else "")

    ICON = 18
    glyph_cache = {}

    def draw_glyph(painter, name):
        """One glyph on an 18 x 18 canvas, stroked and filled with the painter's pen."""
        pen = painter.pen(); color = pen.color()
        line = lambda *xy: painter.drawLine(QPointF(xy[0], xy[1]), QPointF(xy[2], xy[3]))
        ring = lambda x, y, r: painter.drawEllipse(QPointF(x, y), r, r)
        painter.setBrush(Qt.BrushStyle.NoBrush)
        if name == "play":
            path = QPainterPath(); path.moveTo(6, 4); path.lineTo(14.2, 9); path.lineTo(6, 14); path.closeSubpath()
            painter.setBrush(color); painter.drawPath(path)
        elif name == "stop":
            painter.setBrush(color); painter.drawRoundedRect(QRectF(4.6, 4.6, 8.8, 8.8), 2, 2)
        elif name == "tune":
            line(3, 6, 6, 6); line(10.6, 6, 15, 6); ring(8.3, 6, 2.3); line(3, 12, 8, 12); line(12.6, 12, 15, 12); ring(10.3, 12, 2.3)
        elif name == "history":
            ring(9, 9, 6.4); line(9, 9, 9, 5.4); line(9, 9, 11.6, 10.6)
        elif name == "search":
            ring(8, 8, 4.7); line(11.5, 11.5, 15, 15)
        elif name == "plus":
            line(9, 3.6, 9, 14.4); line(3.6, 9, 14.4, 9)
        elif name == "person":
            ring(9, 6.2, 2.9); path = QPainterPath(); path.moveTo(3.6, 15.2); path.cubicTo(3.6, 10.6, 14.4, 10.6, 14.4, 15.2)
            painter.drawPath(path)
        elif name == "close":
            line(4.6, 4.6, 13.4, 13.4); line(13.4, 4.6, 4.6, 13.4)
        elif name == "info":
            ring(9, 9, 6.8); line(9, 8.2, 9, 12.6); painter.setBrush(color); ring(9, 5.7, .55)
        elif name == "alert":
            ring(9, 9, 6.8); line(9, 5.2, 9, 9.8); painter.setBrush(color); ring(9, 12.5, .55)
        elif name == "check":
            ring(9, 9, 6.8); path = QPainterPath(); path.moveTo(5.8, 9.3); path.lineTo(8.1, 11.5); path.lineTo(12.4, 6.9)
            painter.drawPath(path)
        elif name == "warn":
            path = QPainterPath(); path.moveTo(9, 2.9); path.lineTo(15.6, 14.6); path.lineTo(2.4, 14.6); path.closeSubpath()
            painter.drawPath(path); line(9, 7.2, 9, 10.4); painter.setBrush(color); ring(9, 12.6, .55)
        elif name == "block":
            ring(9, 9, 6.8); line(4.3, 13.7, 13.7, 4.3)
        elif name == "question":
            ring(9, 9, 6.8); path = QPainterPath(); path.moveTo(6.8, 7.1); path.cubicTo(6.8, 4.5, 11.2, 4.5, 11.2, 7.1)
            path.cubicTo(11.2, 8.7, 9, 8.9, 9, 10.6); painter.drawPath(path); painter.setBrush(color); ring(9, 12.8, .55)
        elif name == "menu":        # Start: the three lines the pads print on that button
            for y in (5.2, 9, 12.8): line(4, y, 14, y)
        elif name == "select":      # Select (or View/Back): the two overlapping screens its button shows
            heavy = painter.pen(); heavy.setWidthF(2.2); painter.setPen(heavy)       # two thin outlines vanish in a 16 px cap
            painter.drawRoundedRect(QRectF(3.1, 4.5, 8.8, 6.8), 1.8, 1.8)
            painter.drawRoundedRect(QRectF(6.1, 7.3, 8.8, 6.8), 1.8, 1.8)
            painter.setPen(pen)

    def glyph(name, kind="text", hovered=None):
        """A monochrome vector icon; `kind` picks its colors, and its hover (Active) variant. Qt draws that one on a button with
        the focus too: where only the hover changes the button's background, `hovered` says which of the two to draw."""
        colors = theme()
        key = (name, kind, hovered, colors["text"].rgb(), colors["accent"].rgb(), colors["dark"])
        if key in glyph_cache: return glyph_cache[key]
        normal, active = {"text": (colors["text"], colors["text"]),
                          "muted": (colors["muted"], colors["text"]),
                          "accent": (colors["accent_text"], colors["on_accent"]),
                          "danger": (colors["danger"], QColor("white")),
                          "good": (colors["good"], QColor("white")),
                          "warn": (colors["warn"], colors["warn"]),
                          "onaccent": (colors["on_accent"], colors["on_accent"]),
                          "ink": (QColor("#111418"), QColor("#111418"))}[kind]   # on the gamepad layout's white Open
        if hovered is not None: normal = active = active if hovered else normal
        ratio = max(2.0, application.devicePixelRatio())
        icon = QIcon()
        for mode, color in ((QIcon.Mode.Normal, normal), (QIcon.Mode.Active, active),
                            (QIcon.Mode.Disabled, QColor(colors["muted"]))):
            pixmap = QPixmap(round(ICON * ratio), round(ICON * ratio)); pixmap.setDevicePixelRatio(ratio)
            pixmap.fill(Qt.GlobalColor.transparent)
            painter = QPainter(pixmap); painter.setRenderHint(QPainter.RenderHint.Antialiasing)
            pen = painter.pen(); pen.setColor(QColor(color)); pen.setWidthF(1.6)
            pen.setCapStyle(Qt.PenCapStyle.RoundCap); pen.setJoinStyle(Qt.PenJoinStyle.RoundJoin); painter.setPen(pen)
            draw_glyph(painter, name); painter.end()
            icon.addPixmap(pixmap, mode)
        glyph_cache[key] = icon
        return icon

    own_icon = QIcon(str(Path(__file__).with_name("asgard-icon.svg")))
    # Some distributions package Qt's SVG support apart from PyQt6.
    application.setWindowIcon(glyph("play", "accent") if own_icon.pixmap(64, 64).isNull() else own_icon)

    compat_data = {"stamp": None, "data": None}

    def compat_entry(package):
        """The app's compatibility.json entry, read again only when the file changes; untested when it can't be read."""
        try:
            import android_compat
            stamp = android_compat.DATA.stat().st_mtime_ns
            if stamp != compat_data["stamp"]:
                compat_data["data"], compat_data["stamp"] = android_compat.load(), stamp
            return android_compat.entry(compat_data["data"], package)
        except (OSError, ValueError, KeyError, TypeError):
            return {"status": "untested", "evidence": "The compatibility list could not be read."}

    def muted(label):
        label.setForegroundRole(QPalette.ColorRole.PlaceholderText)
        return label

    def scaled(label, factor, bold=False):
        font = label.font(); font.setPointSizeF(font.pointSizeF() * factor); font.setBold(bold); label.setFont(font)
        return label

    def restyle(widget):
        widget.style().unpolish(widget); widget.style().polish(widget)

    def enable(button, on, card):
        """Turn an app's button on or off. Qt passes the focus of a button that goes off to the next one, which looked chosen and was
        a press away from running (Settings, beside an Open that says it is starting): the app's card takes it instead."""
        if not on and card is not None and button.window().focusWidget() is button: card.setFocus()
        button.setEnabled(on)

    def keycap(label, name, side=16):
        """What a hint's key cap shows: the symbol the pad prints on Start (three lines) and Select (two screens), the button's
        own name on any other. The name stays as the accessible name, which is also what tells the two apart."""
        label.setAccessibleName(name)
        symbol = {"Start": "menu", "Select": "select"}.get(name)
        if symbol:
            label.setText(""); label.setPixmap(glyph(symbol, "text").pixmap(side, side))
        else:
            label.setPixmap(QPixmap()); label.setText(name)
        return label

    ClickableLabel = clickable_label_class()

    def adaptive_image(layers, side, inset=0):
        """Android's composition of an adaptive icon (shared with the menu entries). Null if a layer will not load, so the
        card falls back to its placeholder."""
        import android_desktop
        return android_desktop.compose_adaptive(layers, side, inset)

    def icon_image(app, side):
        """The app's icon at about `side` device pixels: its adaptive layers composed, or its one image; null when it has none."""
        layers = app.get("icon_layers")
        return adaptive_image(layers, side, app.get("icon_inset", 0)) if layers else QImage(app["icon"]) if app.get("icon") else QImage()

    def compat_pill():
        """A compatibility pill: the status icon and word on a tint of the status color (QFrame#compat in the stylesheet)."""
        frame = QFrame(); frame.setObjectName("compat")
        row = QHBoxLayout(frame); row.setContentsMargins(8, 2, 10, 2); row.setSpacing(5)
        icon, text = QLabel(), QLabel(); row.addWidget(icon); row.addWidget(text)
        return frame, icon, text

    def show_compat(frame, icon, text, package, size):
        compat = compat_badge(compat_entry(package))
        text.setText(compat["label"]); frame.setToolTip(compat["tip"])
        icon.setFixedSize(size, size); icon.setPixmap(glyph(compat["glyph"], compat["tone"]).pixmap(size, size))
        frame.setProperty("tone", compat["tone"]); restyle(frame)
        for child in (icon, text): restyle(child)

    def artwork(app, size, ratio, palette):
        """Rounded launcher tile at device pixels: the icon filling it (a padded icon is cropped to its
        pixels), or a tinted tile with the game's initial; a hairline keeps pale icons defined."""
        pixmap = QPixmap(round(size * ratio), round(size * ratio))
        pixmap.setDevicePixelRatio(ratio); pixmap.fill(Qt.GlobalColor.transparent)
        painter = QPainter(pixmap)
        painter.setRenderHint(QPainter.RenderHint.Antialiasing); painter.setRenderHint(QPainter.RenderHint.SmoothPixmapTransform)
        path = QPainterPath(); path.addRoundedRect(QRectF(0, 0, size, size), size * .22, size * .22)
        layers = app.get("icon_layers")
        image = icon_image(app, round(size * ratio))
        if not image.isNull():
            box = None if layers else opaque_bounds(image)
            if box and box[2] * box[3] < .97 * image.width() * image.height():
                image = image.copy(*box)
            side = min(image.width(), image.height())
            painter.setClipPath(path); painter.fillPath(path, palette.color(QPalette.ColorRole.Base))
            painter.drawImage(QRectF(0, 0, size, size), image,
                              QRectF((image.width() - side) / 2, (image.height() - side) / 2, side, side))
            painter.setClipping(False)
        else:
            painter.fillPath(path, QColor(tile_color(app["label"])))
            font = painter.font(); font.setPixelSize(round(size * .46)); font.setBold(True); painter.setFont(font)
            painter.setPen(QColor("white"))
            painter.drawText(QRectF(0, 0, size, size), Qt.AlignmentFlag.AlignCenter,
                             next((c.upper() for c in app["label"] if c.isalnum()), "?"))
        ring = QColor(palette.color(QPalette.ColorRole.WindowText)); ring.setAlpha(34)
        painter.setPen(ring); painter.setBrush(Qt.BrushStyle.NoBrush)
        painter.drawRoundedRect(QRectF(.5, .5, size - 1, size - 1), size * .22, size * .22)
        painter.end()
        return pixmap

    PadRow, Page = pad_row_class(), page_class()

    class SheetRow(PadRow):
        def focusInEvent(self, event):
            super().focusInEvent(event)
            if not self.alone: self.page.ensureWidgetVisible(self, 0, 12)      # the pad and the arrow keys walk past the edge of a short window

        def focusNextPrevChild(self, forward):
            """Up, Down and Tab scroll the text above a row that is `alone`: there is no other to go to."""
            if not self.alone: return super().focusNextPrevChild(forward)
            bar, step = self.page.verticalScrollBar(), self.page.viewport().height() // 3
            bar.setValue(bar.value() + (step if forward else -step))
            return True

    class SheetField(QLineEdit):
        """A line of text in a sheet. Up and Down leave it, as they leave a row. With a `unit` it takes a whole number, and writes
        the commas and the unit itself while one types: 68,719 MB."""
        def __init__(self, text, unit=""):
            super().__init__(text)
            self.unit = unit
            if unit: self.textEdited.connect(self.complete)

        def complete(self, text):
            before = sum(c in "0123456789" for c in text[:self.cursorPosition()])
            digits = "".join(c for c in text if c in "0123456789")[:9]
            shown = f"{int(digits):,}" if digits else ""
            self.setText(f"{shown} {self.unit}" if shown else "")
            before = max(0, min(before, len(digits)) - (len(digits) - len(shown.replace(",", ""))))      # leading zeros went
            at = 0
            while before and at < len(shown): before -= shown[at] != ","; at += 1
            self.setCursorPosition(at)

        def keyPressEvent(self, event):
            if event.key() == Qt.Key.Key_Down: self.focusNextChild()
            elif event.key() == Qt.Key.Key_Up: self.focusPreviousChild()
            else: super().keyPressEvent(event)

    class Sheet(QFrame):
        """A menu or a question drawn inside the library window: a dimmed backdrop over it and a panel of rows. The gamepad
        layout uses these in place of popup menus and message boxes, which are windows of their own and take keys and focus
        differently from the cards the pad is known to steer. `fields` are lines to type in, (name, text, example[, unit]): the entry
        that is chosen gets their texts, and Return in the last one chooses the first entry."""
        def __init__(self, window, title, entries, message="", fields=()):
            body = window.centralWidget()
            super().__init__(body)
            self.window_, self.previous, self.loop, self.closed = window, application.focusWidget(), None, False
            self.setObjectName("sheet"); self.setAttribute(Qt.WidgetAttribute.WA_StyledBackground, True)
            outer = QVBoxLayout(self); outer.setAlignment(Qt.AlignmentFlag.AlignCenter)
            self.panel = QFrame(); self.panel.setObjectName("sheetpanel")
            self.panel.setFixedWidth(min(round(560 * window.type_growth), max(320, body.width() - 80)))
            column = QVBoxLayout(self.panel); column.setContentsMargins(22, 20, 22, 20); column.setSpacing(8)
            column.addWidget(scaled(QLabel(title), 1.3, True))
            # Everything under the title scrolls in a window too short for it: squeezed, the rows lost their text.
            content = QWidget(); inner = QVBoxLayout(content); inner.setContentsMargins(0, 0, 0, 0); inner.setSpacing(8)
            self.note = muted(QLabel(message)) if message else None
            if self.note: self.note.setWordWrap(True); inner.addWidget(self.note); inner.addSpacing(4)
            self.page, self.rows = Page(content), []
            self.page.setSizePolicy(QSizePolicy.Policy.Preferred, QSizePolicy.Policy.Maximum)     # a short menu stays short
            self.fields = []
            for name, text, example, *unit in fields:
                field = SheetField(text, *unit); field.setPlaceholderText(example); field.setAccessibleName(name); field.setObjectName("padfield")
                field.returnPressed.connect(self.next_field)
                inner.addWidget(muted(QLabel(name))); inner.addWidget(field); self.fields.append(field)
            for text, run, enabled, tone in entries:
                row = SheetRow(text, None, (lambda d, run=run: self.choose(run) if d > 0 else None), (lambda enabled=enabled: enabled), tone)
                row.setAccessibleName(text); row.page, row.alone = self.page, len(entries) == 1 and not fields
                inner.addWidget(row); self.rows.append(row)
            column.addWidget(self.page); outer.addWidget(self.panel)
            self.setGeometry(body.rect()); self.show(); self.raise_()
            # A centred panel is laid out by its size hint, which guesses a wrapped text's height: give it the real one, in the
            # font the layout's style sets.
            if self.note: self.note.setMinimumHeight(self.note.heightForWidth(self.page.viewport().width())); self.page.updateGeometry()
            window.pages.setEnabled(False)       # the cards underneath cannot take the focus or a click
            self.setFocusPolicy(Qt.FocusPolicy.ClickFocus)
            self.first = next((widget for widget in (*self.fields, *self.rows) if widget.isEnabled()), None)
            if self.first: self.first.setFocus()

        def focusInEvent(self, event):
            """A click beside the rows: the row or field that had the focus keeps it."""
            super().focusInEvent(event)
            last = self.page.widget().focusWidget() or self.first
            if last: last.setFocus()

        def focusNextPrevChild(self, forward):
            """Up, Down and Tab go round the menu's own fields and rows. The window's order leads on to the buttons above the
            cards, which the desktop layout shows and the menu doesn't disable."""
            stops = [widget for widget in (*self.fields, *self.rows) if widget.isEnabled()]
            if not stops: return False
            step, now = 1 if forward else -1, application.focusWidget()
            target = stops[(stops.index(now) + step) % len(stops)] if now in stops else stops[0 if forward else -1]
            target.setFocus(Qt.FocusReason.TabFocusReason if forward else Qt.FocusReason.BacktabFocusReason)
            return True

        def next_field(self):
            """Return in a field: on to the next one, and from the last one the first entry."""
            later = self.fields[self.fields.index(self.sender()) + 1:]
            if later: later[0].setFocus()
            else: self.rows[0].press()

        def choose(self, run):
            if run and self.fields:
                run = functools.partial(run, *(field.text() for field in self.fields))     # read before the sheet goes
            self.close_sheet()
            if run: run() if self.loop is not None else QTimer.singleShot(0, run)

        def close_sheet(self):
            if self.closed: return
            self.closed = True
            window = self.window_
            if window.sheet is self: window.sheet = None
            window.pages.setEnabled(window.sheet_widget is None)      # the settings page may be underneath
            self.hide(); self.deleteLater()
            if self.previous is not None:
                try: self.previous.setFocus()
                except RuntimeError: pass
            window.update_hints()
            if self.loop is not None: self.loop.quit()

        def keyPressEvent(self, event):
            if event.key() == Qt.Key.Key_Escape: self.close_sheet()
            else: super().keyPressEvent(event)

        def mousePressEvent(self, event):
            if not self.panel.geometry().contains(event.position().toPoint()): self.close_sheet()

    def confirm(parent, title, text, action, danger=True):
        """Ask before something, with the action on the button and no theme clip-art. Destructive unless `danger` is False."""
        host = parent if hasattr(parent, "show_sheet") else getattr(parent, "window_", None)
        if host is not None and host.big:      # in the gamepad layout the question is a sheet, not a window of its own
            answer = []
            host.show_sheet(title, [("Cancel", None, True, ""), (action, lambda: answer.append(True), True, "danger" if danger else "")],
                            text, wait=True)
            return bool(answer)
        box = QMessageBox(parent); box.setWindowTitle(title); box.setText(text); box.setIcon(QMessageBox.Icon.NoIcon)
        accept = box.addButton(action, QMessageBox.ButtonRole.DestructiveRole if danger else QMessageBox.ButtonRole.AcceptRole)
        cancel = box.addButton(QMessageBox.StandardButton.Cancel); box.setDefaultButton(cancel); box.setEscapeButton(cancel)
        if danger: accept.setObjectName("danger"); restyle(accept)
        for button in box.buttons(): button.setIcon(QIcon())
        android_gamepad.focus_ring(box)
        box.exec()
        return box.clickedButton() is accept

    class CardInput:
        """Mouse and keys of an app's card or tile (mixed in ahead of its Qt class): a click selects it, a double click,
        Return or Space plays it, the arrows move between apps, and the Menu key or a right click opens its menu."""
        def mousePressEvent(self, event):
            self.window.select(self.app["package"]); super().mousePressEvent(event)

        def mouseDoubleClickEvent(self, event):
            # The app the first click selected. In the gamepad layout that click moved the tiles, and another may be here now.
            self.window.activate_card(self.window.big and self.window.app(self.window.selected) or self.app)

        def focusInEvent(self, event):
            self.window.select(self.app["package"]); super().focusInEvent(event)

        def keyPressEvent(self, event):
            key, package = event.key(), self.app["package"]
            moves = {Qt.Key.Key_Left: (-1, 0), Qt.Key.Key_Right: (1, 0), Qt.Key.Key_Up: (0, -1), Qt.Key.Key_Down: (0, 1)}
            if key in (Qt.Key.Key_Return, Qt.Key.Key_Enter, Qt.Key.Key_Space):
                if application.focusWidget() in (self, None): self.window.activate_card(self.app)       # not for something in it
            elif key == Qt.Key.Key_Up and self.window.big: self.window.focus_hero()     # the app's own Open, just above
            elif key == Qt.Key.Key_Down and not self.window.big: self.window.focus_card_button(self)
            elif key in moves: self.window.move_focus(package, *moves[key])
            elif key == Qt.Key.Key_Menu or key == Qt.Key.Key_F10 and event.modifiers() == Qt.KeyboardModifier.ShiftModifier:
                self.window.card_menu(self.app, self.mapToGlobal(self.rect().center()), keyboard=True)
            else: super().keyPressEvent(event)

        def contextMenuEvent(self, event):
            self.window.select(self.app["package"]); self.window.card_menu(self.app, event.globalPos())

    class HeroButton(QPushButton):
        """The gamepad layout's Open and Settings buttons. A pad walks between them with Up and Down, so the two large buttons
        a mouse clicks are buttons it can choose too; Space and Return press them as they press any QPushButton."""
        def __init__(self, window, text=""):
            super().__init__(text)
            self.window_ = window

        def focusInEvent(self, event):
            super().focusInEvent(event)
            self.update(); self.window_.repaint_selected()
            self.window_.update_hints()          # A presses the button it is on, and the hint bar says which

        def focusOutEvent(self, event):
            super().focusOutEvent(event)
            self.update(); self.window_.repaint_selected()

        def paintEvent(self, event):
            """The button, and a ring while the pad is on it. Drawn here, not in the stylesheet: a rule for `:focus` never
            reached these two buttons, which carry a stylesheet of their own for their shape."""
            super().paintEvent(event)
            if not self.hasFocus(): return
            painter = QPainter(self); painter.setRenderHint(QPainter.RenderHint.Antialiasing)
            width = 5
            pen = painter.pen(); pen.setColor(self.palette().color(QPalette.ColorRole.Highlight)); pen.setWidthF(width)
            painter.setPen(pen); painter.setBrush(Qt.BrushStyle.NoBrush)
            radius = (self.height() - width) / 2
            painter.drawRoundedRect(QRectF(width / 2, width / 2, self.width() - width, self.height() - width), radius, radius)
            painter.end()

        def keyPressEvent(self, event):
            if event.key() in (Qt.Key.Key_Up, Qt.Key.Key_Down): self.window_.hero_move(event.key() == Qt.Key.Key_Down)
            else: super().keyPressEvent(event)

    class Card(CardInput, QFrame):
        """An app in the desktop layout's grid: icon, name, compatibility, last session and its buttons."""
        def __init__(self, window, app):
            super().__init__()
            self.window, self.app, self.art, self.card_width = window, app, None, MIN_CARD
            self.setObjectName("card"); self.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
            self.setSizePolicy(QSizePolicy.Policy.Fixed, QSizePolicy.Policy.Fixed)
            layout = QVBoxLayout(self); layout.setContentsMargins(16, 16, 16, 14); layout.setSpacing(3)
            top = QGridLayout(); top.setContentsMargins(0, 0, 0, 0)
            self.icon = QLabel(); self.icon.setFixedSize(icon_size, icon_size)
            self.badge = QLabel(); self.badge.setObjectName("badge")
            top.addWidget(self.icon, 0, 0, Qt.AlignmentFlag.AlignHCenter)
            top.addWidget(self.badge, 0, 0, Qt.AlignmentFlag.AlignTop | Qt.AlignmentFlag.AlignRight)
            layout.addLayout(top); layout.addSpacing(8)
            centered = Qt.AlignmentFlag.AlignHCenter
            self.title = scaled(QLabel(), 1.1, True); self.title.setAlignment(centered)
            self.compat, self.compat_icon, self.compat_text = compat_pill()
            self.meta = muted(QLabel()); self.meta.setAlignment(centered)
            self.window_of_card = window
            self.line = muted(ClickableLabel()); self.line.setObjectName("line"); self.line.setAlignment(centered)
            self.played = muted(QLabel()); self.played.setAlignment(centered)
            self.developer = muted(QLabel()); self.developer.setWordWrap(True); self.developer.setAlignment(centered)
            self.developer.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            layout.addWidget(self.title)
            row = QHBoxLayout(); row.setContentsMargins(0, 3, 0, 3); row.addStretch(); row.addWidget(self.compat); row.addStretch()
            layout.addLayout(row)
            for widget in (self.meta, self.line, self.played, self.developer): layout.addWidget(widget)
            layout.addSpacing(10)
            actions = QHBoxLayout(); actions.setSpacing(2)
            self.action = QPushButton(); self.action.setObjectName("play")
            self.action.clicked.connect(lambda: window.act(self.app))
            self.gear = QToolButton(); self.gear.setObjectName("tool")
            self.gear.setIcon(glyph("tune", "muted")); self.gear.setIconSize(QSize(ICON, ICON))
            self.gear.setToolTip("App settings"); self.gear.clicked.connect(lambda: window.configure(self.app))
            self.history = QToolButton(); self.history.setObjectName("tool")
            self.history.setIcon(glyph("history", "muted")); self.history.setIconSize(QSize(ICON, ICON))
            self.history.setToolTip("Last session")
            self.history.clicked.connect(lambda: window.toggle_drawer(self.app["package"]))
            actions.addStretch(); actions.addWidget(self.action); actions.addSpacing(4); actions.addWidget(self.gear); actions.addWidget(self.history)
            actions.addStretch()
            for button in (self.action, self.gear, self.history):
                button.setFocusPolicy(Qt.FocusPolicy.StrongFocus); button.installEventFilter(window)
            layout.addLayout(actions)
            self.update_app(app)

        def size_action(self):
            """The Open button is as wide on every card as on the narrowest, whatever it says: cards stretch with the window and the
            drawer, it doesn't. Only larger type makes it wider, on every card alike."""
            self.action.ensurePolished()
            margins = self.layout().contentsMargins(); beside = self.gear.sizeHint().width() + self.history.sizeHint().width() + 12
            width = self.action.fontMetrics().horizontalAdvance
            words = max(width(text) for text in ("Open", "Stop", "Starting…", "Stopping…"))
            self.action.setFixedWidth(max(MIN_CARD - margins.left() - margins.right() - beside, words + ICON + 12,
                                          width("Return to app") + 12))      # which has no icon

        def show_action_icon(self):
            role = self.action.property("role")
            if role == "resume": return self.action.setIcon(QIcon())     # its words take the whole button
            self.action.setIcon(glyph("stop" if role == "stop" else "play", {"stop": "danger", "resume": "good"}.get(role, "accent"),
                                      self.action.underMouse()))

        def stops(self):
            """The card's buttons that can take the focus, from left to right."""
            return [button for button in (self.action, self.gear, self.history) if button.isVisible() and button.isEnabled()]

        def set_width(self, width):
            self.card_width = width; self.setFixedWidth(width); self.relabel(); self.size_action()

        def relabel(self):
            label = self.app["label"]
            words = self.title.fontMetrics().elidedText(label, Qt.TextElideMode.ElideRight, self.card_width - 40)
            self.title.setText(words); self.title.setToolTip(label if words != label else "")
            if getattr(self, "meta_text", None):
                shown = self.meta.fontMetrics().elidedText(self.meta_text, Qt.TextElideMode.ElideRight, self.card_width - 40)
                self.meta.setText(shown); self.meta.setToolTip(self.meta_text if shown != self.meta_text else "")

        def update_app(self, app, pending=None):
            self.app = app
            rule = card_state(app, pending)
            ratio = self.devicePixelRatioF()
            art = (app.get("icon"), str(app.get("icon_layers")), app["label"], ratio, self.palette().cacheKey())
            if art != self.art:
                self.art = art; self.icon.setPixmap(artwork(app, icon_size, ratio, self.palette()))
            version = app.get("version_name") or app.get("version")
            moment = time.localtime(app["installed_at"]) if app.get("installed_at") else None
            installed = moment and "Installed " + time.strftime("%b %d" + ("" if moment.tm_year == time.localtime().tm_year
                                                                           else ", %Y"), moment)
            # Before relabel, which draws it: an update installed over a listed app showed the old version and date.
            self.meta_text = " · ".join(str(x) for x in (version, installed) if x) or " "
            self.relabel()
            self.played.setText(time_played(app) or " ")       # a line on every card, so that they stay as tall as each other
            text, tone = activity_line(app)
            self.line.setText(text); self.line.setProperty("tone", tone)
            # The red line says what went wrong; a click opens the drawer with what to do about it.
            self.line.on_click = (lambda: self.window_of_card.open_drawer(self.app["package"])) if tone else None
            self.line.setToolTip("See what happened" if tone else "")
            if tone: self.line.setCursor(Qt.CursorShape.PointingHandCursor)
            else: self.line.unsetCursor()
            self.line.setForegroundRole(QPalette.ColorRole.WindowText if tone else QPalette.ColorRole.PlaceholderText)
            restyle(self.line)
            show_compat(self.compat, self.compat_icon, self.compat_text, app["package"], 14)
            self.badge.setText(rule["badge"] or ""); self.badge.setVisible(bool(rule["badge"]))
            self.badge.setProperty("state", (rule["badge"] or "").lower()); restyle(self.badge)
            self.action.setText(rule["text"]); enable(self.action, rule["enabled"], self)
            self.action.setProperty("role", rule["action"]); restyle(self.action)
            self.show_action_icon()
            self.action.setIconSize(QSize(ICON, ICON))
            self.gear.setIcon(glyph("tune", "muted")); self.history.setIcon(glyph("history", "muted"))
            self.action.setToolTip(rule.get("reason", ""))
            session = app["session"]
            enable(self.history, bool(session.get("session_id") or app.get("error")), self)
            self.developer.setText(f"{app['package']}\nUID {session.get('uid', '—')} · PID {session.get('pid') or '—'}")
            self.developer.setVisible(self.window.developer_mode())

        def set_selected(self, value):
            self.setProperty("selected", value); restyle(self)

        def set_away(self, value):
            """Whether the focus is on something other than a card: the selected card shows no outline then."""
            if bool(self.property("away")) != value: self.setProperty("away", value); restyle(self)

    class Tile(CardInput, QWidget):
        """An app in the gamepad layout's row: its icon alone, larger and ringed while it is the focused app, with a dot while
        it runs and, in its corner, the pill's icon for what compatibility.json records about it. The focused app's name, state
        and buttons are drawn large above the row (Library.show_hero)."""
        RING = 12   # room around the icon for the focus ring, its dark edge included

        def __init__(self, window, app):
            super().__init__()
            self.window, self.app, self.art, self.pixmap, self.badge, self.mark, self.selected = window, app, None, None, None, None, False
            self.setObjectName("card"); self.setFocusPolicy(Qt.FocusPolicy.StrongFocus)
            self.update_app(app)

        def side(self):
            return round(self.window.tile_side * (TILE_FOCUS if self.selected else 1))

        def update_app(self, app, pending=None):
            self.app = app
            ratio, largest = self.devicePixelRatioF(), round(self.window.tile_side * TILE_FOCUS)
            art = (app.get("icon"), str(app.get("icon_layers")), app["label"], ratio, largest, self.palette().cacheKey())
            rule = card_state(app, pending)
            badge = "Background" if rule["action"] == "resume" else rule["badge"]
            mark = compat_mark(compat_entry(app["package"]))
            changed = art != self.art or badge != self.badge or mark != self.mark   # repaint a tile only when its look changed
            if art != self.art:
                self.art = art; self.pixmap = artwork(app, largest, ratio, self.palette())
            self.badge, self.mark = badge, mark
            self.setToolTip(app["label"] + (" — " + mark[2] if mark else "")); self.setAccessibleName(app["label"])
            self.fit(changed)

        def fit(self, repaint=True):
            outer = self.side() + 2 * self.RING
            if self.width() != outer or self.height() != outer: self.setFixedSize(outer, outer)
            elif repaint: self.update()

        def set_selected(self, value):
            if value != self.selected: self.selected = value; self.fit()

        def paintEvent(self, event):
            fade = self.window.row_fade(self)
            if fade is None:
                painter = QPainter(self); self.draw(painter); painter.end(); return
            # Drawn apart, so that the fade thins out the tile alone and not the backdrop already behind it.
            ratio = self.devicePixelRatioF(); layer = QPixmap(round(self.width() * ratio), round(self.height() * ratio))
            layer.setDevicePixelRatio(ratio); layer.fill(Qt.GlobalColor.transparent)
            painter = QPainter(layer); self.draw(painter); painter.end()
            painter = QPainter(layer); painter.setCompositionMode(QPainter.CompositionMode.CompositionMode_DestinationIn)
            painter.fillRect(self.rect(), fade); painter.end()
            painter = QPainter(self); painter.drawPixmap(0, 0, layer); painter.end()

        def draw(self, painter):
            painter.setRenderHint(QPainter.RenderHint.Antialiasing); painter.setRenderHint(QPainter.RenderHint.SmoothPixmapTransform)
            side = self.side(); box = QRectF((self.width() - side) / 2, (self.height() - side) / 2, side, side)
            painter.drawPixmap(box, self.pixmap, QRectF(self.pixmap.rect()))
            pen = painter.pen()
            if self.selected:
                # A dark edge under the light ring, so the selection stays visible over a pale icon or a light backdrop.
                outline = box.adjusted(-8, -8, 8, 8); radius = side * .22 + 8; painter.setBrush(Qt.BrushStyle.NoBrush)
                pen.setColor(QColor(0, 0, 0, 160)); pen.setWidthF(9.5); painter.setPen(pen)
                painter.drawRoundedRect(outline, radius, radius)
                # Faint while the pad is on the hero's buttons: one bright ring at a time says what A presses.
                pen.setColor(QColor(255, 255, 255, 80 if self.window.hero_focused() else 255)); pen.setWidthF(4.5); painter.setPen(pen)
                painter.drawRoundedRect(outline, radius, radius)
            if self.badge:        # Running, Background or Starting
                radius = max(6.0, side * .07); centre = QPointF(box.right() - radius * 1.5, box.top() + radius * 1.5)
                pen.setColor(QColor("#16191f")); pen.setWidthF(3); painter.setPen(pen)
                painter.setBrush(QColor({"Running": "#3ddc84", "Background": "#9aa4b2"}.get(self.badge, "#f2a73b")))
                painter.drawEllipse(centre, radius, radius)
            if self.mark:         # what is recorded about this app: the pill's own icon, on a dark disc so any art leaves it readable
                mark, tone, _ = self.mark
                colors = theme(); disc = side * .30; size = disc * .86; pad = side * .045
                painter.save()
                painter.translate(box.right() - pad - (disc + size) / 2, box.bottom() - pad - (disc + size) / 2)
                painter.scale(size / 18, size / 18)
                scale = size / 18; pen = painter.pen()
                pen.setCapStyle(Qt.PenCapStyle.RoundCap); pen.setJoinStyle(Qt.PenJoinStyle.RoundJoin)
                painter.setPen(Qt.PenStyle.NoPen); painter.setBrush(QColor(16, 19, 24, 235))
                painter.drawEllipse(QPointF(9, 9), disc / 2 / scale, disc / 2 / scale)
                pen.setColor(colors[tone] if tone in colors else colors["muted"]); pen.setWidthF(1.9 / scale)
                painter.setPen(pen); draw_glyph(painter, mark)
                painter.restore()

    class Backdrop(QWidget):
        """The library window's body. In the gamepad layout it draws the focused app's art behind everything, blurred (scaled
        down to a few pixels and back up, doubling at each step: one large bilinear step leaves a lattice of visible kinks) and
        darkened toward the text on the left and the row at the bottom."""
        def __init__(self, window):
            super().__init__()
            self.window_, self.key, self.art, self.cover, self.cover_size = window, None, None, None, None

        def set_app(self, app):
            """Draw `app`'s art from now on; None for none (an empty library)."""
            key = (app.get("icon"), str(app.get("icon_layers")), app["label"]) if app else None
            if key == self.key: return
            self.key, self.cover, self.art = key, None, None
            if app is None: self.update(); return
            image = icon_image(app, 128)
            if image.isNull():
                image = QImage(1, 1, QImage.Format.Format_ARGB32); image.fill(QColor(tile_color(app["label"])))
            free, smooth = Qt.AspectRatioMode.IgnoreAspectRatio, Qt.TransformationMode.SmoothTransformation
            self.art = image.scaled(24, 24, free, smooth)
            self.update()

        def paintEvent(self, event):
            if not self.window_.big: return
            painter = QPainter(self); width, height = self.width(), self.height()
            painter.fillRect(self.rect(), QColor("#0d1014"))
            if self.art is not None:
                if self.cover is None or self.cover_size != (width, height):
                    self.cover_size, image, smooth = (width, height), self.art, Qt.TransformationMode.SmoothTransformation
                    while image.width() * 2 < max(width, height):
                        image = image.scaled(image.width() * 2, image.height() * 2, Qt.AspectRatioMode.IgnoreAspectRatio, smooth)
                    self.cover = QPixmap.fromImage(image.scaled(width, height, Qt.AspectRatioMode.KeepAspectRatioByExpanding, smooth))
                painter.drawPixmap((width - self.cover.width()) // 2, (height - self.cover.height()) // 2, self.cover)
            shade = QLinearGradient(0, 0, width * .75, height)
            shade.setColorAt(0, QColor(0, 0, 0, 120)); shade.setColorAt(1, QColor(0, 0, 0, 215))
            painter.fillRect(self.rect(), shade)
            floor = QLinearGradient(0, height * .55, 0, height)
            floor.setColorAt(0, QColor(0, 0, 0, 0)); floor.setColorAt(1, QColor(0, 0, 0, 200))
            painter.fillRect(self.rect(), floor)
            painter.end()

    class RowScroll(QScrollArea):
        """The gamepad layout's row of tiles: it scrolls sideways, also to a mouse wheel turned up and down."""
        def wheelEvent(self, event):
            delta, bar = event.angleDelta(), self.horizontalScrollBar()
            bar.setValue(bar.value() - (delta.y() or delta.x())); event.accept()

    class GoogleAccounts(QDialog):
        """Accounts signed in on this device. Sign-in is microG's own window with Google's page."""
        def __init__(self, window):
            super().__init__(window)
            self.window_, self.signing_in = window, False
            self.setWindowTitle("Google account")
            layout = QVBoxLayout(self); layout.setContentsMargins(16, 14, 16, 14); layout.setSpacing(12)
            heading = QHBoxLayout()
            badge = QLabel("Experimental"); badge.setObjectName("badge"); heading.addWidget(badge); heading.addStretch()
            layout.addLayout(heading)
            self.intro = muted(QLabel("Sign in once, then allow each app that should use the account in its settings. "
                                      "Sign-in opens microG's window showing Google's own page; your password goes to "
                                      "Google, never to Asgard. This is experimental: some apps and Google services "
                                      "may not work with it."))
            self.intro.setWordWrap(True); layout.addWidget(self.intro)
            self.accounts = QListWidget(); self.accounts.setMinimumHeight(90); layout.addWidget(self.accounts)
            self.hint = muted(QLabel()); self.hint.setWordWrap(True); layout.addWidget(self.hint)
            row = QHBoxLayout()
            self.sign_in = QPushButton("Sign in with Google…")
            self.sign_in.clicked.connect(lambda: self.open_window("sign-in"))
            self.settings = QPushButton("microG settings…")
            self.settings.setToolTip("Device registration, attestation and other Google services settings")
            self.settings.clicked.connect(lambda: self.open_window("settings"))
            self.remove = QPushButton("Remove")
            self.remove.clicked.connect(self.remove_selected)
            close = QPushButton("Close"); close.clicked.connect(self.accept)
            for widget in (self.sign_in, self.settings, self.remove): row.addWidget(widget)
            row.addStretch(); row.addWidget(close); layout.addLayout(row)
            self.accounts.itemSelectionChanged.connect(self.update_buttons)
            android_gamepad.focus_ring(self)
            self.timer = QTimer(self); self.timer.timeout.connect(self.refresh); self.timer.start(1500)
            self.refresh()

        def showEvent(self, event):
            super().showEvent(event)
            self.fit()

        def fit(self):
            """Room for every button's whole label, and for the wrapped lines: a layout does not grow a dialog for those."""
            margins = self.layout().contentsMargins()
            buttons = self.findChildren(QPushButton)
            for button in buttons: button.setMinimumWidth(button.sizeHint().width())
            width = max(560, sum(b.sizeHint().width() for b in buttons) + 3 * self.layout().spacing() + 40 + margins.left() + margins.right())
            self.setFixedWidth(width)
            inner = width - margins.left() - margins.right()
            for label in (self.intro, self.hint): label.setFixedHeight(label.heightForWidth(inner))
            self.accounts.setVisible(bool(getattr(self, "found", [])))
            self.layout().activate(); self.adjustSize()

        def update_buttons(self):
            self.remove.setEnabled(bool(self.accounts.selectedItems()) and not self.signing_in)
            self.sign_in.setEnabled(not self.signing_in); self.settings.setEnabled(not self.signing_in)

        def refresh(self):
            def listed(code, output):
                try:
                    if code: raise ValueError(short_error(output))
                    found = [x["name"] for x in json_output(output)[0]]
                except (ValueError, KeyError, TypeError) as error:
                    self.hint.setText("Couldn't read the accounts: " + str(error)[:200]); return
                selected = {x.text() for x in self.accounts.selectedItems()}
                self.accounts.clear()
                for name in found:
                    self.accounts.addItem(name)
                    if name in selected: self.accounts.item(self.accounts.count() - 1).setSelected(True)
                self.update_hint(found)
            self.window_.command(["google", "accounts", "--json"], listed)
            def status(code, output):
                try: state = json_output(output)[0].get("state") if not code else None
                except ValueError: state = None
                active = state in ACTIVE
                if active != self.signing_in: self.signing_in = active; self.update_buttons(); self.update_hint(None)
            self.window_.command(["status", "com.google.android.gms", "--json"], status)

        def update_hint(self, found):
            if found is not None: self.found = found
            if self.signing_in and self.window_.google_requester:
                self.hint.setText(f"{self.window_.google_requester} asked for Google sign-in. Finish in the open Google "
                                  "window; the account appears here when it closes.")
            elif self.signing_in:
                self.hint.setText("A microG window is open. Finish there; the account appears here when it closes.")
            elif not getattr(self, "found", []):
                self.hint.setText("No Google account is signed in. Sign in here, then allow the apps that should use it.")
            else:
                self.hint.setText("Allowed apps pick up account changes the next time they start.")
            self.update_buttons()
            self.fit()

        def open_window(self, action):
            def started(code, output):
                if code: self.hint.setText("Couldn't open the window: " + short_error(output))
                self.refresh()
            self.signing_in = True; self.update_buttons()
            self.window_.command(["google", action], started)

        def remove_selected(self):
            items = self.accounts.selectedItems()
            if not items: return
            name = items[0].text()
            if not confirm(self, "Remove account", f"Sign {name} out of every app on this device?", "Remove"): return
            def removed(code, output):
                if code: self.hint.setText("Couldn't remove the account: " + short_error(output))
                self.refresh()
            self.window_.command(["google", "remove", name], removed)

    class Library(QMainWindow):
        def __init__(self):
            super().__init__()
            self.state = state
            self.emu = Path(os.path.abspath(emu if emu is not None else android_paths.emulator()))
            from android_steam import is_steamos
            self.steamos = is_steamos()
            self.jobs, self.pending, self.cards = set(), {}, {}
            self.refreshing, self.outdated, self.apps, self.columns = False, False, [], 0
            self.checking_updates = False                  # the updates dialog is open
            self.installer_open = False                    # an installer it opened may be replacing files: no commands
            # The look for a new release every UPDATE_INTERVAL (watch_updates): the thread's Future, the version installed, and the newer one if any.
            self.watching_updates, self.update_look, self.update_retry = False, None, 0.0
            self.installed, self.update = "", None
            self.icons_scanned = None
            self.warned = ""   # the last warning Asgard printed before its output, shown once
            self.selected, self.drawer_package, self.drawer_stamp, self.drawer_scanned = None, None, None, 0
            self.order, self.announce = [], None
            self.settings = settings or QSettings("Asgard", "Library")
            # layout: the one chosen in the library menu, desktop or big (the gamepad layout). Without a choice (or with the auto
            # of earlier versions) it is the desktop one, and the gamepad one in Steam's Game Mode.
            chosen = str(self.settings.value("layout", ""))
            self.pad_layout = chosen if chosen in ("desktop", "big") else "big" if android_gamepad.in_game_mode() else "desktop"
            self.big, self.pad_reader, self.pad_name = False, None, ""
            self.type_growth, self.type_fit = 1, (False, 1)      # see fit_type
            self.fullscreen_wanted, self.was_active, self.tile_side, self.hero_text = False, set(), TILE_LIMITS[0], 14
            self.sheet, self.sheet_widget = None, None   # the open Sheet; the settings page while it is drawn in this window
            self.metrics, self.polled, self.install_queue, self.install_batch = None, 0.0, [], None
            self.setup_status, self.setting_up, self.notice_action_run = None, False, None  # what asgard setup --check last said
            self.setWindowTitle("Asgard"); self.setAcceptDrops(True)
            screen = self.screen().availableGeometry().size()       # a Steam Deck's at 150% is 853x533
            self.setMinimumSize(QSize(720, 480).boundedTo(screen))
            self.setWindowIcon(application.windowIcon()); self.theming = False
            body = self.backdrop = Backdrop(self); outer = QVBoxLayout(body)
            outer.setContentsMargins(24, 20, 24, 16); outer.setSpacing(12)
            heading = self.header = QHBoxLayout(); heading.setSpacing(10)
            titles = self.titles = QVBoxLayout(); titles.setSpacing(0)
            self.heading = scaled(QLabel("App library"), 1.8, True); titles.addWidget(self.heading)
            self.summary = muted(QLabel()); titles.addWidget(self.summary)
            self.library_menu_button = QPushButton("Library menu")
            self.library_menu_button.setObjectName("ghost")
            self.library_menu_button.setToolTip("Open the library menu (Alt+L)")
            self.library_menu_button.clicked.connect(self.launcher_menu)
            titles.addSpacing(6); titles.addWidget(self.library_menu_button, alignment=Qt.AlignmentFlag.AlignLeft)
            self.library_menu_shortcut = QShortcut(QKeySequence("Alt+L"), self)
            self.library_menu_shortcut.activated.connect(self.launcher_menu)
            heading.addLayout(titles); heading.addStretch()
            self.search = QLineEdit(); self.search.setObjectName("search"); self.search.setPlaceholderText("Search apps")
            self.search.setClearButtonEnabled(True)
            self.search_action = self.search.addAction(glyph("search", "muted"), QLineEdit.ActionPosition.LeadingPosition)
            self.search.textChanged.connect(lambda: self.render(True))
            self.sort_menu, self.sort_group = QMenu(self), QActionGroup(self)
            for key, text in SORTS:
                action = self.sort_menu.addAction(text); action.setCheckable(True); action.setData(key)
                self.sort_group.addAction(action)
                action.triggered.connect(lambda _, key=key: self.set_sort(key))
            self.sort_button = QPushButton(); self.sort_button.setObjectName("sort")
            self.sort_button.setMenu(self.sort_menu); self.sort_button.setToolTip("Sort apps")
            self.load_sort()
            self.install_button = QPushButton(glyph("plus", "onaccent"), "Install APK…")
            self.install_button.setObjectName("primary"); self.install_button.setIconSize(QSize(ICON, ICON))
            self.install_button.clicked.connect(self.install)
            self.google_requester, self.google_refusals = None, set()
            self.google_button = QPushButton(glyph("person", "text"), "Google account")
            self.google_button.setObjectName("ghost"); self.google_button.setToolTip("Google account (experimental)…")
            self.google_button.setIconSize(QSize(ICON, ICON)); self.google_button.clicked.connect(self.google_account)
            self.updates_button = QPushButton("Updates…"); self.updates_button.setObjectName("ghost")
            self.updates_button.clicked.connect(self.check_updates)
            self.search.setMinimumWidth(140); self.search.setMaximumWidth(380)
            heading.addWidget(self.search); heading.addWidget(self.sort_button)
            heading.addWidget(self.updates_button); heading.addWidget(self.google_button); heading.addWidget(self.install_button)
            self.steam_button = None
            if self.steamos:
                self.steam_button = QPushButton("Steam shortcut…"); self.steam_button.setObjectName("ghost")
                self.steam_button.setToolTip("Prepare a Steam shortcut for the library")
                self.steam_button.clicked.connect(lambda: self.prepare_steam())
                heading.addWidget(self.steam_button)
            self.header_stops = [widget for widget in (self.library_menu_button, self.search, self.sort_button, self.updates_button, self.google_button,
                                                       self.install_button, self.steam_button) if widget]
            for widget in self.header_stops: widget.installEventFilter(self)         # Down goes to the cards (arrow_from)
            self.clock = scaled(QLabel(), 1.4, True); self.clock.hide(); heading.addWidget(self.clock)   # the gamepad layout's
            outer.addLayout(heading)
            self.progress = QFrame(); self.progress.setObjectName("progress")
            row = QHBoxLayout(self.progress); row.setContentsMargins(12, 8, 12, 8)
            self.progress_text = QLabel(); self.progress_text.setTextFormat(Qt.TextFormat.PlainText)
            bar = QProgressBar(); bar.setRange(0, 0); bar.setMaximumWidth(220)
            row.addWidget(self.progress_text, 1); row.addWidget(bar)
            self.progress.hide(); outer.addWidget(self.progress)
            self.notice = QFrame(); self.notice.setObjectName("notice")
            row = QHBoxLayout(self.notice); row.setContentsMargins(12, 8, 8, 8)
            self.notice_icon = QLabel(); self.notice_text = QLabel(); self.notice_text.setWordWrap(True)
            self.notice_text.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            self.notice_details = QPushButton("Last session"); self.notice_details.setObjectName("ghost")
            self.notice_details.clicked.connect(
                lambda: self.open_drawer(self.notice_details.property("package")))
            self.notice_action = QPushButton(); self.notice_action.setObjectName("ghost"); self.notice_action.hide()
            self.notice_action.clicked.connect(lambda: self.notice_action_run and self.notice_action_run())
            close = QToolButton(); close.setAutoRaise(True)
            close.setObjectName("tool"); close.setIcon(glyph("close", "muted")); close.clicked.connect(self.dismiss_notice)
            row.addWidget(self.notice_icon); row.addWidget(self.notice_text, 1); row.addWidget(self.notice_details)
            row.addWidget(self.notice_action); row.addWidget(close)
            self.notice.hide(); outer.addWidget(self.notice)
            self.notice_stops = [self.notice_details, self.notice_action, close]
            for button in self.notice_stops: button.installEventFilter(self)          # the arrows walk them (arrow_from)
            self.notice_timer = QTimer(self); self.notice_timer.setSingleShot(True); self.notice_timer.timeout.connect(self.notice_over)
            middle = QHBoxLayout(); middle.setSpacing(12)
            self.pages = QStackedWidget()
            self.scroll = QScrollArea(); self.scroll.setWidgetResizable(True); self.scroll.setFrameShape(QFrame.Shape.NoFrame)
            grid_body = QWidget(); self.grid = QGridLayout(grid_body)
            self.grid.setContentsMargins(0, 0, GUTTER, 0); self.grid.setSpacing(spacing)
            self.grid.setAlignment(Qt.AlignmentFlag.AlignTop | Qt.AlignmentFlag.AlignLeft)
            self.scroll.setWidget(grid_body); self.pages.addWidget(self.scroll)
            self.scroll.viewport().installEventFilter(self); self.scroll.setFocusPolicy(Qt.FocusPolicy.NoFocus)      # its cards take it
            empty = QWidget(); column = QVBoxLayout(empty); column.addStretch()
            self.empty_title = scaled(QLabel(), 1.5, True); self.empty_hint = muted(QLabel()); self.empty_hint.setWordWrap(True)
            self.empty_hint.setFixedWidth(420)
            self.empty_install = QPushButton(glyph("plus", "onaccent"), "Install APK…")
            self.empty_install.setObjectName("primary"); self.empty_install.setIconSize(QSize(ICON, ICON))
            self.empty_install.clicked.connect(self.install)
            for widget in (self.empty_title, self.empty_hint, self.empty_install):
                if isinstance(widget, QLabel): widget.setAlignment(Qt.AlignmentFlag.AlignCenter)
                column.addWidget(widget, 0, Qt.AlignmentFlag.AlignHCenter)
            column.setSpacing(10); column.addStretch(); self.pages.addWidget(empty)
            self.pages.addWidget(self.build_cinema())
            middle.addWidget(self.pages, 1); middle.addWidget(self.build_drawer())
            outer.addLayout(middle, 1)
            self.developer_box = self.build_developer(); outer.addWidget(self.developer_box)
            outer.addWidget(self.build_hints())
            self.setCentralWidget(body)
            android_gamepad.focus_ring(self, lambda widget: not self.big and isinstance(widget, QAbstractButton), self.mark_cards)
            # Nothing is selected on launch, and clicking empty space leaves the search box.
            body.setFocusPolicy(Qt.FocusPolicy.ClickFocus); body.setFocus()
            self.drop_hint = QLabel("<div style='font-size: 22pt; font-weight: 600'>Drop to install</div>"
                                    "<div style='margin-top: 6px'>APK, APKM, APKS or XAPK</div>", body)
            self.drop_hint.setObjectName("drop"); self.drop_hint.setAlignment(Qt.AlignmentFlag.AlignCenter)
            self.drop_hint.hide()
            geometry = self.settings.value("geometry")
            if not (geometry and self.restoreGeometry(geometry)):
                size = QSize(1080, 720); self.resize(size.boundedTo(screen))
                if size.boundedTo(screen) != size: self.setWindowState(Qt.WindowState.WindowMaximized)
            self.timer = QTimer(self); self.timer.timeout.connect(self.tick); self.timer.start(1500)
            # A live session says so in its folder when its state changes: the cards need not wait for the next poll.
            self.sessions = QFileSystemWatcher(self)
            self.session_changed = QTimer(self); self.session_changed.setSingleShot(True); self.session_changed.setInterval(50)
            self.sessions.directoryChanged.connect(lambda _: self.session_changed.start())
            self.session_changed.timeout.connect(lambda: None if self.isMinimized() or not self.isVisible() else self.refresh())
            # Running times count in seconds, so they get a tick of their own while an app runs (render starts and stops it).
            # Four a second: at one, a tick that comes late skips a second.
            self.play_timer = QTimer(self); self.play_timer.setInterval(250); self.play_timer.timeout.connect(self.tick_playing)
            if self.pad_layout == "big": self.set_big(True)
            self.render(True); self.refresh()

        def build_cinema(self):
            """The gamepad layout's page: the focused app large (name, compatibility, last session, Open and Settings) over one
            row of tiles. The pad lives in the row and steps up to the two buttons with Up."""
            page = QWidget(); column = QVBoxLayout(page); column.setContentsMargins(8, 0, 0, 0); column.setSpacing(0)
            self.hero_title = QLabel(); self.hero_title.setObjectName("herotitle")
            self.hero_compat, self.hero_compat_icon, self.hero_compat_text = compat_pill()
            self.hero_line = muted(ClickableLabel()); self.hero_line.setObjectName("line")
            details = QHBoxLayout(); details.setSpacing(14)
            for widget in (self.hero_compat, self.hero_line): details.addWidget(widget)
            details.addStretch()
            self.hero_play = HeroButton(self); self.hero_play.setObjectName("heroplay")
            self.hero_play.clicked.connect(lambda: self.on_selected_soon(self.act))
            self.hero_settings = HeroButton(self, "Settings"); self.hero_settings.setObjectName("herosettings")
            self.hero_settings.clicked.connect(lambda: self.on_selected_soon(self.configure))
            buttons = QHBoxLayout(); buttons.setSpacing(18)
            for button in (self.hero_play, self.hero_settings):
                button.setFocusPolicy(Qt.FocusPolicy.StrongFocus); buttons.addWidget(button)
            buttons.addStretch()
            self.row_scroll = RowScroll(); self.row_scroll.setObjectName("row"); self.row_scroll.setWidgetResizable(True)
            self.row_scroll.setFrameShape(QFrame.Shape.NoFrame)
            self.row_scroll.setHorizontalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
            self.row_scroll.setVerticalScrollBarPolicy(Qt.ScrollBarPolicy.ScrollBarAlwaysOff)
            strip = QWidget(); self.row = QHBoxLayout(strip); self.row.setContentsMargins(0, 0, 24, 0)
            self.row.setSpacing(TILE_GAP); self.row.addStretch(); self.row_scroll.setWidget(strip)
            self.row_scroll.viewport().setAutoFillBackground(False); strip.setAutoFillBackground(False)
            bar = self.row_scroll.horizontalScrollBar()          # which tiles fade changes with both (row_fade)
            for moved in (bar.valueChanged, bar.rangeChanged): moved.connect(lambda *_: self.row_scroll.viewport().update())
            column.addStretch(3); column.addWidget(self.hero_title); column.addSpacing(8); column.addLayout(details)
            column.addSpacing(26); column.addLayout(buttons); column.addStretch(2); column.addWidget(self.row_scroll)
            return page

        def fit_type(self):
            """Size the window's general type: the desktop's own in the grid; in the gamepad layout BIG_FONT times it, and larger
            on a big screen (type_growth), so the hints, menus and clock keep up with the name and the tiles. True when it
            changed: the stylesheet, which sizes the key caps, is then due."""
            growth = 1
            if self.big:
                wanted = min(TYPE_LIMIT, round(self.height() * TYPE_SHARE), round(self.width() * TYPE_WIDTH_SHARE))
                growth = max(1, wanted / (QFontInfo(base_font).pixelSize() * BIG_FONT))
            if self.type_fit == (self.big, growth): return False
            self.type_fit, self.type_growth = (self.big, growth), growth
            font = QFont(base_font)
            if self.big: font.setPointSizeF(font.pointSizeF() * BIG_FONT * growth)
            application.setFont(font)
            for label, factor in ((self.heading, 1.8), (self.clock, 1.4), (self.empty_title, 1.5), (self.drawer_title, 1.1)):
                label.setFont(base_font); scaled(label, factor * growth, True)     # sized when built, so they follow by hand
            self.drawer.setFixedWidth(round(340 * growth))
            self.empty_hint.setFixedWidth(round(420 * growth)); self.fit_empty_hint()
            return True

        def fit_empty_hint(self):
            self.empty_hint.setFixedHeight(max(0, self.empty_hint.heightForWidth(self.empty_hint.maximumWidth())))   # -1: no text yet

        def fit_cinema(self):
            """Size the gamepad layout to the window: the tiles to a share of its height, and the name and the type with them."""
            if not self.big: return
            if self.fit_type(): self.setStyleSheet(make_style(theme(), True, self.type_growth)); self.update_hints()
            height = self.height()
            side = max(TILE_LIMITS[0], min(TILE_LIMITS[1], round(height * TILE_SHARE)))
            if side != self.tile_side:
                self.tile_side = side
                for tile in self.cards.values(): tile.update_app(tile.app, self.pending.get(tile.app["package"]))
            self.row_scroll.setFixedHeight(round(side * TILE_FOCUS) + 2 * Tile.RING + 6)
            def sized(widget, pixels, weight=None):
                font = QFont(widget.font()); font.setPixelSize(pixels)
                if weight is not None: font.setWeight(weight)
                widget.setFont(font)
            sized(self.hero_title, max(34, min(104, round(height * .082))), QFont.Weight.ExtraBold)
            self.hero_text = max(14, min(30, round(height * .025)))      # the pill, the badge and the last-session line
            for label in (self.hero_compat_text, self.hero_line): sized(label, self.hero_text)
            pixels = max(15, min(32, round(height * .027))); tall = round(pixels * 2.1)
            for button in (self.hero_play, self.hero_settings):
                sized(button, pixels, QFont.Weight.Bold); button.setFixedHeight(tall)
                # A pill at any size; the ring while the pad is on it is drawn by the button (HeroButton.paintEvent).
                button.setStyleSheet(f"border-radius: {tall // 2}px; padding: 0 {pixels}px;")
            self.hero_play.setIconSize(QSize(round(pixels * .8), round(pixels * .8)))
            self.show_hero()

        def row_fade(self, tile):
            """The gradient that fades `tile` out at an end of the row that has more beyond it, or None for a tile drawn whole.
            It is narrower than the room reveal_selected leaves beside the selected tile, which therefore never fades."""
            view, bar = self.row_scroll.viewport(), self.row_scroll.horizontalScrollBar()
            width = view.width(); edge = min(self.tile_side * TILE_FADE, width / 3)
            left, right = (edge if more else 0 for more in (bar.value() > bar.minimum(), bar.value() < bar.maximum()))
            x = tile.mapTo(view, QPoint(0, 0)).x()
            if not (left or right) or (x >= left and x + tile.width() <= width - right): return None
            fade = QLinearGradient(-x, 0, width - x, 0)
            for at, alpha in ((0, 0 if left else 255), (left / width, 255), (1 - right / width, 255), (1, 0 if right else 255)):
                fade.setColorAt(at, QColor(0, 0, 0, alpha))
            return fade

        def show_hero(self):
            """The focused app, large: its name, compatibility, last session, and its Open and Settings buttons."""
            app = self.app(self.selected)
            if not self.big: return
            self.backdrop.set_app(app)
            if app is None: return
            rule = card_state(app, self.pending.get(app["package"]))
            label = app["label"]
            shown = self.hero_title.fontMetrics().elidedText(label, Qt.TextElideMode.ElideRight, max(200, self.pages.width() - 40))
            self.hero_title.setText(shown); self.hero_title.setToolTip(label if shown != label else "")
            show_compat(self.hero_compat, self.hero_compat_icon, self.hero_compat_text, app["package"], round(self.hero_text * .9))
            text, tone = self.hero_status(app)
            self.hero_line.setText(text); self.hero_line.setProperty("tone", tone)
            self.hero_line.on_click = (lambda: self.open_drawer(app["package"])) if tone else None
            self.hero_line.setForegroundRole(QPalette.ColorRole.WindowText if tone else QPalette.ColorRole.PlaceholderText)
            restyle(self.hero_line)
            self.hero_play.setText(rule["text"]); enable(self.hero_play, rule["enabled"], self.cards.get(app["package"]))
            self.hero_play.setToolTip(rule.get("reason", ""))
            self.hero_play.setIcon(glyph("stop" if rule["action"] == "stop" else "play", "ink"))

        def on_selected(self, run):
            app = self.app(self.selected)
            if app: run(app)

        def app_artwork(self, app, side):
            """An app's rounded tile at `side` pixels, as the console's row draws it, for the pages drawn inside this window."""
            return artwork(app, side, max(2.0, application.devicePixelRatio()), self.palette())

        def compat_status(self, package):
            """The word on the app's compatibility pill, or None for an app nobody has tested."""
            mark = compat_mark(compat_entry(package))
            return mark and mark[2]

        def show_compat_report(self, app):
            """The test's result and the tips, for someone without a mouse to hover the pill with."""
            self.show_sheet(f"{app['label']}: {self.compat_status(app['package'])}", [("Close", None, True, "")],
                            "\n\n".join(compat_lines(compat_entry(app["package"]))))

        def compat_report(self, package):
            """The app's compatibility pill beside the first sentence of what the test found; hovering says all of it. None for an
            app nobody has tested."""
            entry = compat_entry(package)
            if compat_mark(entry) is None: return None
            pill, icon, text = compat_pill(); show_compat(pill, icon, text, package, 14)
            report = QWidget(); report.setToolTip(pill.toolTip())
            row = QHBoxLayout(report); row.setContentsMargins(0, 0, 0, 0); row.setSpacing(10)
            line = QLabel(re.split(r"(?<=[.!?])\s", entry["evidence"])[0]); line.setWordWrap(True)
            line.setForegroundRole(QPalette.ColorRole.PlaceholderText)
            row.addWidget(pill); row.addWidget(line, 1)
            return report

        def hero_status(self, app):
            """The hero's one status line: what the app is doing, with the time it has been playing. One line, not a badge and
            a line saying the same thing twice."""
            pending = self.pending.get(app["package"])
            if pending: return ("Starting…" if pending == "play" else "Stopping…"), ""
            text, tone = activity_line(app)
            return " · ".join(filter(None, (text, time_played(app)))), tone

        def tick_playing(self):
            """Keep the running times counting between polls."""
            if self.isMinimized() or not self.isVisible(): return
            if self.big: self.tick_hero(); return
            for card in self.cards.values():
                if card.app["session"].get("state") != "running": continue
                text, _ = activity_line(card.app)
                if text != card.line.text(): card.line.setText(text)
                if card.played.text() != (played := time_played(card.app) or " "): card.played.setText(played)

        def tick_hero(self):
            """Keep the hero's running time counting between polls; nothing else about the app changes every second."""
            if not self.big or self.sheet_active(): return
            app = self.app(self.selected)
            if app is None or app["session"].get("state") not in ACTIVE: return
            text, _ = self.hero_status(app)
            if text != self.hero_line.text(): self.hero_line.setText(text)

        def on_selected_soon(self, run):
            """A hero button's action, run after the press that asked for it is delivered. Opening a page from inside the
            button's own event leaves the button holding the mouse and the key it was pressed with, and the page then takes
            neither; the card menu (a sheet) defers the same way. The app is the one selected when the button was pressed."""
            app = self.app(self.selected)
            if app: QTimer.singleShot(0, lambda: run(app))

        def build_hints(self):
            """The bar of button hints at the bottom of the gamepad layout; its keys are drawn by the stylesheet. A click on
            a hint does what its button does, so a mouse reaches everything the pad does."""
            self.hints = QFrame(); self.hints.setObjectName("hints")
            row = QHBoxLayout(self.hints); row.setContentsMargins(4, 10, 4, 0); row.setSpacing(24)
            self.hint_parts, self.hint_boxes = [], []
            for _ in range(6):
                box = QWidget(); pair = QHBoxLayout(box); pair.setContentsMargins(0, 0, 0, 0); pair.setSpacing(8)
                key, text = ClickableLabel(), muted(ClickableLabel()); key.setObjectName("padkey")
                for label in (key, text):
                    label.setCursor(Qt.CursorShape.PointingHandCursor); pair.addWidget(label)
                    label.setSizePolicy(QSizePolicy.Policy.Fixed, QSizePolicy.Policy.Preferred)
                self.hint_parts.append((key, text)); self.hint_boxes.append(box); row.addWidget(box)
            row.addStretch(); self.hints.hide()
            return self.hints

        def update_hints(self):
            if not self.big: return
            reader = self.pad_reader
            label = reader.label if reader else (lambda button, default: default)
            app = self.app(self.selected)
            rule = card_state(app, self.pending.get(app["package"])) if app else None
            if self.sheet_active():
                shown = ((label(android_gamepad.SOUTH, "A"), "Choose", True, None), ("", "", False, None), ("", "", False, None),
                         ("", "", False, None), (label(android_gamepad.EAST, "B"), "Back", True, None), ("", "", False, None))
            else:
                closing = self.drawer.isVisible() or self.notice.isVisible()
                history = bool(app and (app["session"].get("session_id") or app.get("error")))   # something to look at
                # On the hero's buttons A presses the one it is on; on a tile it plays or stops the app. An empty library has only
                # its Install button, and nothing to sort or open a menu for.
                if app is None: primary, run = "Install APK…", self.empty_install.click
                elif self.hero_play.hasFocus(): primary, run = (self.hero_play.text() or "Open"), self.hero_play.click
                elif self.hero_settings.hasFocus(): primary, run = "Settings", self.hero_settings.click
                else: primary, run = rule["text"], lambda: self.on_selected(self.activate_card)
                shown = ((label(android_gamepad.SOUTH, "A"), primary, True, run),
                         (label(android_gamepad.WEST, "X"), "Sort", app is not None, self.cycle_sort),
                         (label(android_gamepad.NORTH, "Y"), "Menu", app is not None,
                          lambda: self.on_selected(lambda app: self.card_menu(app, None, keyboard=True))),
                         ("Select", "Last session", history and not self.drawer.isVisible(), self.show_details),
                         (label(android_gamepad.EAST, "B"), "Close" if closing else "Leave full screen",
                          closing or self.isFullScreen(), self.go_back),
                         ("Start", "Library menu", True, self.launcher_menu))
            for box, (key, text), (name, words, visible, run) in zip(self.hint_boxes, self.hint_parts, shown):
                keycap(key, name, round(16 * self.type_growth)); text.setText(words); box.setVisible(visible)
                # The stylesheet's min-width is an explicit minimum, which a layout honours over the Fixed policy.
                key.setMinimumWidth(key.sizeHint().width())
                key.on_click = text.on_click = run
            self.fit_hints()

        def fit_hints(self):
            """Narrow the gaps between the hints until they fit the window (its smallest width included)."""
            row = self.hints.layout(); row.setSpacing(24)
            if row.minimumSize().width() > self.centralWidget().width() - 48: row.setSpacing(10)

        def set_big(self, on, remember=False):
            """The gamepad layout (the focused app large over one row of tiles, in its own dark colors, with button hints and
            none of the controls that need a mouse) or the desktop one (a grid of cards)."""
            nonlocal base_palette
            if remember: self.settings.setValue("layout", "big" if on else "desktop"); self.pad_layout = "big" if on else "desktop"
            if on == self.big: return
            if on:            # while the desktop cards are still there: both re-render them
                self.search.clear()                      # a filter the gamepad layout has no box to show or clear
                self.developer_toggle.setChecked(False)
            self.big = on; self.load_sort()
            self.theming = True                          # apply_theme follows, once
            if on: base_palette = QPalette(application.palette())
            application.setPalette(cinema_palette() if on else base_palette)
            self.theming = False
            self.fit_type()                              # apply_theme restyles below, once the old cards are gone
            for widget in (self.library_menu_button, self.search, self.sort_button, self.updates_button, self.google_button,
                           self.install_button, self.developer_box):
                widget.setVisible(not on)
            if self.steam_button is not None: self.steam_button.setVisible(not on)
            # A click on the background leaves the search box in the desktop layout. Here it would only leave the tile, the row or
            # the button that the keys and the pad act on.
            self.backdrop.setFocusPolicy(Qt.FocusPolicy.NoFocus if on else Qt.FocusPolicy.ClickFocus)
            self.hints.setVisible(on); self.clock.setVisible(on); self.heading.setText("Asgard" if on else "App library")
            self.clock.setText(time_of_day(time.localtime()))
            for card in self.cards.values():             # a grid's cards or a row's tiles: the other layout builds its own
                (self.grid if on else self.row).removeWidget(card); card.hide(); card.deleteLater()
            # No card, no place in the layout: restyling resizes the viewport at once, and reflow() walks the order.
            self.cards.clear(); self.order = []; self.fit_cinema(); self.apply_theme(); self.update_hints()
            self.backdrop.update()
            QTimer.singleShot(0, self.focus_card)

        def choose_layout(self, big):
            """The Start menu's layout entry: remembered, and the gamepad layout full screen, as it opens."""
            self.set_big(big, remember=True); self.set_fullscreen(big)

        def focus_card(self):
            """Focus the selected card, else the first one; the empty library's button when there are none."""
            card = self.cards.get(self.selected) or (self.cards.get(self.order[0]) if self.order else None)
            if card is not None and card.isVisible(): card.setFocus(); self.reveal(card)
            elif self.pages.currentIndex() == 1 and self.empty_install.isVisible(): self.empty_install.setFocus(); return True
            return card is not None

        def focus_hero(self):
            """Up from the row: the focused app's own buttons, which a mouse reaches by clicking them."""
            (self.hero_settings if self.hero_settings.hasFocus() else self.hero_play).setFocus()
            self.update_hints()

        def hero_focused(self):
            return self.hero_play.hasFocus() or self.hero_settings.hasFocus()

        def repaint_selected(self):
            """The selected tile's ring is faint while the hero's buttons have the focus (Tile.paintEvent)."""
            tile = self.cards.get(self.selected)
            if self.big and tile is not None: tile.update()

        def hero_move(self, down):
            """Up and Down among the hero's two buttons; Down past Settings returns to the selected tile."""
            if not down: self.hero_play.setFocus()
            elif self.hero_play.hasFocus(): self.hero_settings.setFocus()
            else: self.focus_card()
            self.update_hints()

        def pad_wake(self):
            """A pad press while nothing it can use has the focus: put the focus on a card. In the desktop layout that is all the
            press is for (True), since no card showed it was selected; there the pad also goes to every button and the search box,
            as the arrow keys do. The gamepad layout always rings its selected tile, so the press goes on to act on it. The hero's
            own buttons count as somewhere the pad already is."""
            focused = application.focusWidget()
            if not self.big and focused is not None and isinstance(focused, (Card, QAbstractButton, QLineEdit)): return False
            if focused is not None and (focused.objectName() == "card" or focused in (self.hero_play, self.hero_settings)):
                return False
            self.focus_card(); return not self.big

        def pad_action(self, action):
            """What only the library does with a pad action; True when it took the action. Menus and dialogs, which
            have their own keys, get all of them."""
            if application.activePopupWidget() or application.activeModalWidget(): return False
            if self.sheet is not None and action == "back":
                self.sheet.close_sheet(); return True
            if self.sheet_active(): return False      # its rows (or the settings page, with its own Start and Y) take the rest
            if self.pad_wake(): return True
            if action == "sort": self.cycle_sort()
            elif action == "options": self.launcher_menu()
            elif action == "details": self.show_details()
            elif action == "back" and self.search.hasFocus(): self.leave_search()
            elif action == "back": self.go_back()
            elif action == "menu" and isinstance(application.focusWidget().parentWidget(), Card):       # Y on a card's button
                card = application.focusWidget().parentWidget()
                self.card_menu(card.app, card.mapToGlobal(card.rect().center()), keyboard=True)
            elif action in ("page_up", "page_down") and self.selected in self.order:
                if self.big:     # a row's width of tiles
                    step = max(1, self.row_scroll.viewport().width() // (self.tile_side + TILE_GAP))
                else:            # a screenful of the grid's rows
                    card = self.cards[self.selected]
                    step = max(1, self.scroll.viewport().height() // (card.height() + GAP)) * self.columns
                index = self.order.index(self.selected) + (1 if action == "page_down" else -1) * step
                target = self.cards[self.order[max(0, min(len(self.order) - 1, index))]]
                target.setFocus(); self.reveal(target)
            else: return False
            return True

        def cycle_sort(self):
            keys = [key for key, _ in SORTS]
            self.set_sort(keys[(keys.index(self.sort_mode) + 1) % len(keys)])
            self.show_notice("Sorted by " + dict(SORTS)[self.sort_mode].lower(), timeout=1500)

        def show_details(self):
            """The pad's Select: what the card's red line or history button opens with a mouse. Pressed again, it closes."""
            app = self.app(self.selected)
            if app and (app["session"].get("session_id") or app.get("error")): self.toggle_drawer(app["package"])
            else: self.show_notice("Nothing has been recorded for this app yet.", timeout=2500)

        def go_back(self):
            """B or Esc: close the drawer or the notice; with neither open, go back to the cards from a button of the desktop
            layout, then leave full screen. It never quits the library."""
            if self.drawer.isVisible(): self.close_drawer()
            elif self.notice.isVisible(): self.dismiss_notice()
            elif not self.big and isinstance(application.focusWidget(), QAbstractButton) and self.order: self.focus_card()
            elif self.isFullScreen(): self.set_fullscreen(False)
            self.update_hints()

        def sheet_active(self):
            return self.sheet is not None or self.sheet_widget is not None

        def show_sheet(self, title, entries, message="", wait=False, fields=()):
            """A menu or question inside this window: entries are (text, run, enabled, tone). With `wait` it returns when the
            sheet closes, running the chosen entry first, like a message box."""
            if self.sheet is not None: self.sheet.close_sheet()
            sheet = self.sheet = Sheet(self, title, entries, message, fields)
            self.update_hints()
            if wait:
                # Registered first (self.sheet), so the pad and the hints already know a sheet is open while this waits.
                sheet.loop = QEventLoop(); sheet.loop.exec()
            return sheet

        def layout_overlays(self):
            body = self.centralWidget()
            if self.sheet_widget is not None: self.sheet_widget.reposition()
            if self.sheet is not None: self.sheet.setGeometry(body.rect()); self.sheet.raise_()      # over that page

        def launcher_menu(self):
            """Open the same Library menu from either layout and every input method."""
            if self.sheet_active(): return
            setup = bool(self.setup_status and self.setup_status["can_set_up"] and not self.setting_up)
            self.show_sheet("Library", [
                *([("Set up Asgard…", self.setup_asgard, True, "")] if setup else []),
                *([self.update_entry()] if self.update else []),       # first, where the gamepad layout's menu opens
                ("Install APK…", self.install, True, ""), ("Google account…", self.google_account, True, ""),
                *([] if self.update else [self.update_entry()]),
                ("Disk cache limit…", self.disk_cache_limit, True, ""),
                *([] if android_gamepad.in_game_mode() else      # Game Mode shows no file manager
                  [("Open saved files", lambda: self.open_path(shared_folder()), shared_folder().is_dir(), "")]),
                *([("Steam shortcut…", self.prepare_steam, True, "")] if self.steamos else []),
                ("Sort by " + ("recently opened" if self.sort_mode == "name" else "name"), lambda: self.pad_action("sort"), True, ""),
                ("Desktop layout" if self.big else "Gamepad layout", lambda: self.choose_layout(not self.big), True, ""),
                ("Leave full screen" if self.isFullScreen() else "Full screen",
                 lambda: self.set_fullscreen(not self.isFullScreen()), True, ""),
                ("About Bifrost…", self.about, True, ""),
                ("Quit the library", self.close, True, "danger")])

        def update_blocker(self):
            if self.setting_up:
                return "Let Asgard finish setting up before updating."
            if self.install_batch or self.pending or any(job.property("blocksUpdate") for job in self.jobs):
                return "Wait for app installation and launch commands to finish before updating."
            from android_sessions import update_session_blocker
            try:
                states = dict.fromkeys((self.state, android_paths.state_root().resolve()))
            except (OSError, RuntimeError):
                return "Couldn't confirm which Android apps are running. Close them and try again."
            for state in states:
                if detail := update_session_blocker(state):
                    return detail
            return None

        def update_entry(self):
            return (f"Update to {self.update}…" if self.update else "Check for updates…", self.check_updates, True, "")

        def read_disk_cache_limit(self):
            """The limit as the emulator says it ("8 GiB"), or "" from one that can't."""
            try:
                said = subprocess.run([str(self.emu), "--print-config"], capture_output=True, text=True, timeout=5).stderr
                return re.search(r'^disk_cache_total = "([^"]+)"$', said, re.M)[1]
            except (OSError, subprocess.SubprocessError, TypeError): return ""

        def disk_cache_limit(self):
            """How much the JIT disk cache may take for all apps together. The size is in Bifrost's own config file, not in the
            library's settings: every process that uses the cache cleans it up, so all of them have to read the same one."""
            now = self.read_disk_cache_limit()
            if not now: self.show_notice("Couldn't read the disk cache limit.", error=True); return
            def tags(size):
                words = [word for word, true in (("default", size == DISK_CACHE_LIMIT), ("current", size == now)) if true]
                return size + (f" ({', '.join(words)})" if words else "")
            number, unit = now.split(" ", 1); own = f"{int(number):,} {unit}"
            offered = now in DISK_CACHE_LIMITS
            folder = disk_cache_folder(os.environ); used = disk_cache_used(folder)
            sheet = self.show_sheet("Disk cache limit", [
                *[(tags(size), functools.partial(self.set_disk_cache_limit, size), True, "") for size in DISK_CACHE_LIMITS],
                ("Custom…" if offered else f"Custom ({own}, current)…", lambda: self.ask_disk_cache_limit(own if unit == "MB" else ""), True, ""),
                *([] if android_gamepad.in_game_mode() else      # Game Mode shows no file manager
                  [("Open folder", lambda: self.open_path(folder), used > 0, "")]),
                ("Cancel", None, True, "")],
                "Saved code helps apps start faster. All apps share this space, and the least recently used is removed first.\n"
                f"In use: {used / (1 << 30):.1f} GiB")
            sheet.rows[DISK_CACHE_LIMITS.index(now) if offered else len(DISK_CACHE_LIMITS)].setFocus()      # a stray press changes nothing

        def ask_disk_cache_limit(self, size=""):
            self.show_sheet("Custom limit", [("Save", self.set_disk_cache_limit, True, ""), ("Cancel", None, True, "")],
                            fields=[("From 1,073 to 68,719 MB", size, "20,000 MB", "MB")])

        def set_disk_cache_limit(self, size):
            size = size.strip()
            if re.fullmatch(r"[\d,\s]+", size): size += " MB"
            try: done = subprocess.run([str(self.emu), "--jit-disk-cache-limit", size], capture_output=True, text=True, timeout=5)
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                self.show_notice(f"Couldn't save the disk cache limit: {error}", error=True); return
            if done.returncode == 2:
                self.show_notice("Enter a size from 1,073 to 68,719 MB.", error=True)
            elif done.returncode: self.show_notice("Couldn't save the disk cache limit. " + done.stderr.strip(), error=True)
            else:
                notes = [line for line in done.stdout.splitlines() if line.startswith("Note: ")]      # what overrides the saved size
                self.show_notice(" ".join([f"Disk cache limit set to {size}. It applies the next time an app starts.", *notes]), timeout=8000)

        def updates_automatic(self):
            return str(self.settings.value("updates/automatic", "true")).lower() != "false"

        def set_updates_automatic(self, on):
            self.settings.setValue("updates/automatic", "true" if on else "false")
            self.watch_updates()

        def updates_checked(self, within):
            """Did the last look for a release that worked happen in the last `within` seconds?"""
            try: checked = float(self.settings.value("updates/checked", 0))
            except (TypeError, ValueError): return False
            return 0 <= time.time() - checked < within

        def watch_updates(self):
            """Every two hours, unless it's switched off, ask GitHub on a thread whether a newer release is out, and say so. The answer
            is kept, so a library opened again sooner says it without asking."""
            if not self.watching_updates: return
            if self.update_look is None:
                due = self.updates_automatic() and not self.updates_checked(UPDATE_INTERVAL) and time.monotonic() >= self.update_retry
                if self.installed and not due: return
                self.update_look = android_updates.in_background(
                    lambda: (self.emulator_version().split()[-1], android_updates.check(ROOT).version if due else None))
            if not self.update_look.done(): return
            look, self.update_look = self.update_look, None
            try: self.installed, newest = look.result()
            except Exception as error:      # no connection, or GitHub said no: try again later, without a word
                log.info("no update check: %s", error); self.update_retry = time.monotonic() + UPDATE_RETRY
                self.installed = self.installed or self.emulator_version().split()[-1]; newest = None
            if newest:
                self.settings.setValue("updates/checked", time.time()); self.settings.setValue("updates/newest", newest)
            self.show_update()

        def show_update(self):
            """Put a newer release on the Updates button and in the menus, and in the notice until that is closed."""
            newest = str(self.settings.value("updates/newest", ""))
            self.update = newest if self.updates_automatic() and android_updates.newer(newest, self.installed) else None
            self.updates_button.setText(f"Update to {self.update}" if self.update else "Updates…")
            self.updates_button.setProperty("news", bool(self.update)); restyle(self.updates_button); self.fit_header()
            if self.update and self.update != self.settings.value("updates/seen", "") and not self.notice.isVisible() and not self.setting_up:
                self.show_notice(f"Bifrost {self.update} is out. You have {self.installed}."
                                 + (" You can update from the library menu." if self.big else ""), action=("Update…", self.check_updates))

        def in_notice(self):
            focused = application.focusWidget()
            return not self.big and focused is not None and self.notice.isAncestorOf(focused)

        def enter_notice(self):
            """Focus the first button of the notice, the one that closes it if it has no other. False without a notice."""
            if not self.notice.isVisible(): return False
            next(button for button in self.notice_stops if button.isVisible() and button.isEnabled()).setFocus()
            return True

        def hide_notice(self):
            if self.in_notice() and not self.focus_card(): self.centralWidget().setFocus()
            self.notice.hide()

        def notice_over(self):
            """Its time is up. It stays while someone is on its buttons, or their next Return would press something else."""
            if self.in_notice(): self.notice_timer.start(1000)
            else: self.hide_notice()

        def dismiss_notice(self):
            """Closed by hand. The notice about a release then stays away until the next release."""
            if self.update and self.notice_action_run == self.check_updates: self.settings.setValue("updates/seen", self.update)
            self.hide_notice()

        def check_updates(self):
            if self.checking_updates:
                return
            self.checking_updates = True
            try:
                updated = android_updates.dialog(self, ROOT, self.update_blocker, self.set_installer_open,
                                                 installed=self.installed or self.emulator_version().split()[-1])
            finally:
                self.checking_updates = self.installer_open = False
            if updated:
                self.close()  # the installer updated the files; a new launcher loads the new code
            else:
                self.refresh()

        def set_installer_open(self, is_open):
            self.installer_open = is_open

        def prepare_steam(self, app=None):
            import html
            from android_steam import add_command, instructions, prepare_target
            try:
                target = prepare_target(self.state, self.emu, app)
                direct = add_command(target) is not None
                details = ("Steam adds " + (app["label"] if app else "the Asgard library") + " to the account that is signed in. "
                           "If it's already in your Steam library, keep using that one.") if direct else \
                    instructions(target, steamos=self.steamos)
            except (OSError, ValueError) as error:
                self.show_sheet("Couldn't prepare the Steam shortcut", [("Close", None, True, "")],
                                "<qt>" + html.escape(str(error)) + "</qt>")
                return
            self.show_sheet("Add to the Steam library", [
                *([("Add to Steam", lambda: self.add_to_steam(target), True, "")] if direct else []),
                *([] if android_gamepad.in_game_mode() else      # Game Mode shows no file manager
                  [("Show the launch file", lambda: self.open_path(target.parent), True, "")]),
                ("Copy its path", lambda: application.clipboard().setText(str(target)), True, ""),
                ("Close", None, True, "")],
                "<qt>" + html.escape(details).replace("\n", "<br>") + "</qt>")

        def add_to_steam(self, target):
            import html
            from android_steam import add_to_steam, instructions
            try:
                add_to_steam(target)
            except (OSError, ValueError) as error:
                self.show_sheet("Couldn't reach Steam", [("Close", None, True, "")],
                                "<qt>" + html.escape(f"{error}\n{instructions(target, steamos=self.steamos)}").replace("\n", "<br>") + "</qt>")
                return
            self.show_notice(f"Sent to Steam. Look for {target.stem} in your Steam library.")

        def set_fullscreen(self, on):
            self.fullscreen_wanted = on
            if on: self.showFullScreen()
            else: self.showNormal()

        def present(self):
            """Show the window in front, full screen if that is how it was asked for. Otherwise only a minimised (or unasked
            full screen) state is cleared: showNormal() would also un-maximise it, so a maximised library shrank whenever a
            game ended and brought it back."""
            if self.fullscreen_wanted: self.showFullScreen()
            else:
                self.setWindowState(self.windowState() & ~(Qt.WindowState.WindowMinimized | Qt.WindowState.WindowFullScreen))
                self.show()
            self.raise_(); self.activateWindow()

        def build_drawer(self):
            self.drawer = QFrame(); self.drawer.setObjectName("drawer"); self.drawer.setFixedWidth(340)
            layout = QVBoxLayout(self.drawer); layout.setContentsMargins(16, 12, 10, 14); layout.setSpacing(8)
            top = QHBoxLayout(); top.addWidget(muted(QLabel("LAST SESSION"))); top.addStretch()
            close = QToolButton(); close.setAutoRaise(True)
            close.setObjectName("tool"); close.setIcon(glyph("close", "muted")); close.clicked.connect(self.close_drawer)
            top.addWidget(close); layout.addLayout(top)
            self.drawer_title = scaled(QLabel(), 1.1, True); self.drawer_title.setWordWrap(True)
            self.drawer_body = QLabel(); self.drawer_body.setWordWrap(True); self.drawer_body.setTextFormat(Qt.TextFormat.RichText)
            self.drawer_body.setAlignment(Qt.AlignmentFlag.AlignTop | Qt.AlignmentFlag.AlignLeft)
            self.drawer_body.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            body = QScrollArea(); body.setWidgetResizable(True); body.setFrameShape(QFrame.Shape.NoFrame); body.setWidget(self.drawer_body)
            layout.addWidget(self.drawer_title); layout.addWidget(body, 1)
            self.open_log = QPushButton("Open full log"); self.open_log.setObjectName("ghost")
            self.open_log.clicked.connect(lambda: self.open_path(session_log(self.drawer_app()["session"])))
            self.open_folder = QPushButton("Open session folder"); self.open_folder.setObjectName("ghost")
            self.open_folder.clicked.connect(lambda: self.open_path(str(Path(log).parent)
                if (log := session_log(self.drawer_app()["session"])) else None))
            self.copy_report = QPushButton("Copy report"); self.copy_report.setObjectName("ghost")
            self.copy_report.setToolTip("Copies what went wrong, the device the app saw, your system, CPU and graphics card, without your user name, "
                                        "mail address or web addresses")
            self.copy_report.clicked.connect(self.copy_crash_report)
            layout.addWidget(self.copy_report); layout.addWidget(self.open_log); layout.addWidget(self.open_folder)
            self.drawer_stops = [close, self.copy_report, self.open_log, self.open_folder]
            for button in self.drawer_stops: button.installEventFilter(self)          # the arrows walk them (arrow_from)
            self.drawer.hide()
            return self.drawer

        def build_developer(self):
            box = QWidget(); layout = QVBoxLayout(box); layout.setContentsMargins(0, 0, 0, 0); layout.setSpacing(6)
            self.developer_toggle = QToolButton(); self.developer_toggle.setText("Developer")
            self.developer_toggle.setCheckable(True); self.developer_toggle.setAutoRaise(True)
            self.developer_toggle.setToolButtonStyle(Qt.ToolButtonStyle.ToolButtonTextBesideIcon)
            self.developer_toggle.setArrowType(Qt.ArrowType.RightArrow)
            self.developer_toggle.toggled.connect(self.toggle_developer)
            layout.addWidget(self.developer_toggle)
            self.developer = QFrame(); self.developer.setObjectName("developer")
            panel = QVBoxLayout(self.developer); panel.setContentsMargins(12, 10, 12, 10)
            self.trace = QCheckBox("Trace Java framework calls (apps with a Java Activity only)")
            self.trace.setToolTip("NativeActivity apps launch without tracing")
            row = QHBoxLayout(); self.path = muted(QLabel()); self.path.setTextInteractionFlags(Qt.TextInteractionFlag.TextSelectableByMouse)
            choose = QPushButton("Choose library…"); choose.clicked.connect(self.choose)
            row.addWidget(QLabel("Library folder:")); row.addWidget(self.path, 1); row.addWidget(choose)
            panel.addWidget(self.trace)
            panel.addLayout(row)
            self.developer_stops = [self.developer_toggle, self.trace, choose]
            for widget in self.developer_stops: widget.installEventFilter(self)          # the arrows walk them (arrow_from)
            self.path.setText(str(self.state)); self.developer.hide(); layout.addWidget(self.developer)
            return box

        def developer_mode(self):
            return self.developer_toggle.isChecked()

        def toggle_developer(self, shown):
            self.developer_toggle.setArrowType(Qt.ArrowType.DownArrow if shown else Qt.ArrowType.RightArrow)
            self.developer.setVisible(shown)
            if not shown: self.trace.setChecked(False)
            self.path.setText(str(self.state))
            for card in self.cards.values(): card.developer.setVisible(shown)
            self.render(True); self.update_drawer(force=True)

        def command(self, args, done=None, env=None, progress=None):
            """Run an asgard command. `progress(line)` gets each line of its output as it arrives; `done(code, output)` ends it."""
            process = QProcess(self)
            process.setProperty("blocksUpdate", args[0] not in ("list", "status")
                                and args[:2] not in (["setup", "--check"], ["google", "accounts"]))
            label, routine, began = command_label(args), args[0] in ROUTINE, time.monotonic()
            if not routine: log.info("run: %s", label)
            process.setProcessChannelMode(QProcess.ProcessChannelMode.MergedChannels)
            received, pending = [], [b""]
            def read():
                data = bytes(process.readAllStandardOutput())
                received.append(data)
                if progress:
                    pending[0] += data
                    *lines, pending[0] = pending[0].split(b"\n")
                    for line in lines:
                        if line.strip(): progress(line.decode(errors="replace").strip())
            process.readyReadStandardOutput.connect(read)
            if env:
                environment = QProcessEnvironment.systemEnvironment()
                for key, value in env.items(): environment.insert(key, value)
                process.setProcessEnvironment(environment)
            self.jobs.add(process)
            def finished(code, status):
                read()
                output = b"".join(received).decode(errors="replace")
                self.jobs.discard(process); process.deleteLater()
                took, crashed = time.monotonic() - began, status != QProcess.ExitStatus.NormalExit
                if code or crashed:
                    # A Google command's error can repeat an account name: its text stays out of the log.
                    detail = "" if args[:1] == ["google"] else ": " + short_error(output)
                    log.warning("%s failed (exit %s%s, %.1f s)%s", label, code, ", crashed" if crashed else "", took, detail)
                elif not routine: log.info("%s done (%.1f s)", label, took)
                if done: done(code, output)
            process.finished.connect(finished)
            def failed(error):
                if error == QProcess.ProcessError.FailedToStart:
                    self.jobs.discard(process); process.deleteLater()
                    log.error("%s could not start: %s", label, process.errorString())
                    self.show_notice("Couldn't run Asgard: " + process.errorString(), error=True)
                    if done: done(1, process.errorString())
            process.errorOccurred.connect(failed)
            process.start(sys.executable, [str(ROOT / "Scripts/Android/asgard.py"), "--state-root", str(self.state),
                                           "--emu", str(self.emu), *args])

        def refresh(self):
            """List the apps again. Asked for while a listing is under way, that one's answer may be older than what just
            changed: it is dropped and the apps are listed once more."""
            if self.installer_open: return
            if self.refreshing: self.outdated = True; return
            self.refreshing, self.outdated, self.polled = True, False, time.monotonic()
            requested_state = self.state
            def loaded(code, output):
                self.refreshing = False
                if self.installer_open: return  # no icon refresh or app activity while the installer can replace files
                if requested_state != self.state or self.outdated: self.refresh(); return
                try:
                    if code: raise ValueError(short_error(output))
                    # System apps (microG's sign-in window) are not games.
                    listed, warning = json_output(output)
                    self.apps = sorted((a for a in listed if not a.get("system")),
                                       key=lambda a: (a["label"].casefold(), a["package"]))
                except (ValueError, KeyError) as error:
                    self.show_notice("Couldn't read the app library: " + str(error)[:300], error=True); return
                if warning != self.warned:
                    self.warned = warning
                    if warning: self.show_notice(short_error(warning), error=True)
                self.google_request(listed)
                active = {a["package"] for a in self.apps if a["session"].get("state") in ACTIVE}
                if self.big and self.was_active - active and not self.isActiveWindow(): self.present()
                self.was_active = active
                self.watch_sessions()
                self.render(); self.update_drawer()
                # Apps installed before adaptive icons were read get theirs once, without holding up the window.
                if self.icons_scanned != self.state and any(a.get("icon_unscanned") for a in self.apps):
                    self.icons_scanned = self.state
                    self.command(["refresh-icons"], lambda code, output: self.refresh())
                app = self.app(self.announce)
                if app:
                    self.announce = None; self.select(app["package"])
                    self.show_notice(f"{app['label']} is installed.", timeout=8000)
            self.command(["list", "--json"], loaded)

        def render(self, relayout=False):
            query = self.search.text().casefold()
            visible = [a for a in sort_apps(self.apps, self.sort_mode)
                       if query in (a["label"] + " " + a["package"]).casefold()]
            for package in set(self.cards) - {a["package"] for a in self.apps}:
                self.cards.pop(package).deleteLater()
            for app in self.apps:
                card = self.cards.get(app["package"])
                if card is None:
                    card = self.cards[app["package"]] = (Tile if self.big else Card)(self, app); relayout = True
                    card.set_selected(app["package"] == self.selected)
                else:
                    card.update_app(app, self.pending.get(app["package"]))
            order = [a["package"] for a in visible]
            if relayout or order != self.order: self.reflow(order)
            if self.big and self.order and self.selected not in self.order: self.select(self.order[0])   # the hero shows one
            else: self.show_hero()
            self.update_hints()
            self.update_summary()
            playing = any(a["session"].get("state") == "running" for a in self.apps)
            if playing != self.play_timer.isActive(): self.play_timer.start() if playing else self.play_timer.stop()
            if not self.apps:
                self.empty_title.setText("No apps yet")
                self.empty_hint.setText("Install an APK, APKM, APKS or XAPK file, or drop one anywhere in this window.")
                self.fit_empty_hint()
                self.empty_install.show(); self.pages.setCurrentIndex(1)
            elif not visible:
                self.empty_title.setText("No matches")
                self.empty_hint.setText(f"No installed app matches “{self.search.text()}”.")
                self.fit_empty_hint()
                self.empty_install.hide(); self.pages.setCurrentIndex(1)
            else:
                self.pages.setCurrentIndex(2 if self.big else 0)

        def update_summary(self):
            running = sum(a["session"].get("state") in ACTIVE for a in self.apps)
            self.summary.setText(f"{len(self.apps)} app{'s' * (len(self.apps) != 1)}" + (f" · {running} running" if running else "")
                                 + (f" · {self.pad_name} connected" if self.pad_name else ""))

        def pad_status(self, name):
            """The controller the library sees, shown beside the app count so that it is plain whether one is in use."""
            self.pad_name = name; self.update_summary()

        def reflow(self, order=None):
            if order is not None: self.order = order
            focused = application.focusWidget()
            keep = focused.app["package"] if focused is not None and focused.objectName() == "card" else None
            hero = focused if focused in (self.hero_play, self.hero_settings) else None
            # Hiding a focused Open button moves focus to the next card. Hiding every
            # card in turn scrolls the desktop grid to the bottom when a launch reorders it.
            visible = set(self.order)
            for package, card in self.cards.items():
                (self.row if self.big else self.grid).removeWidget(card)
                if self.big or package not in visible: card.hide()
            previous = None
            self.order = [package for package in self.order if package in self.cards]
            if self.big:                             # one row: Up and Down have nowhere to go
                self.columns, self.metrics = max(1, len(self.order)), None
            else:
                columns, width = grid_metrics(self.scroll.viewport().width() - GUTTER)
                self.columns, self.metrics = columns, (columns, width)
            for index, package in enumerate(self.order):
                card = self.cards[package]
                if self.big: self.row.insertWidget(index, card, 0, Qt.AlignmentFlag.AlignVCenter)
                else: card.set_width(width); self.grid.addWidget(card, index // columns, index % columns)
                card.show()
                if previous: QWidget.setTabOrder(previous, card)
                previous = card
            if keep in self.order: self.cards[keep].setFocus()
            elif hero is not None: hero.setFocus()
            if self.big: QTimer.singleShot(0, self.reveal_selected)      # an app started from Open moves to the front of the row
            self.mark_cards()                                              # cards made just now know nothing of the focus

        def eventFilter(self, watched, event):
            if event.type() == QEvent.Type.KeyPress and not self.big and self.arrow_from(watched, event.key()): return True
            if event.type() in (QEvent.Type.Enter, QEvent.Type.Leave) and isinstance(watched.parent(), Card): watched.parent().show_action_icon()
            # The viewport gets its size after the window's own resize event, so only
            # its own Resize carries the width the grid must fill. Qt still delivers events while the window is torn
            # down (PySide6 at exit), when the scroll area may be gone: a filter that raised there would abort under PyQt6.
            if event.type() == QEvent.Type.Resize:
                try:
                    viewport = self.scroll.viewport()
                except RuntimeError:
                    return False
                if not self.big and watched is viewport and grid_metrics(viewport.width() - GUTTER) != self.metrics:
                    self.reflow()
            return super().eventFilter(watched, event)

        def resizeEvent(self, event):
            super().resizeEvent(event)
            self.layout_overlays(); self.fit_cinema()
            if self.big: self.fit_hints()
            self.fit_header()

        def fit_header(self):
            """Fit the grid's header to the window. The Google button loses its words first; then the buttons that are in the
            Library menu too go, one at a time, so none is ever squeezed or cut off."""
            if self.big: return
            margins = self.backdrop.layout().contentsMargins()
            room = self.backdrop.width() - margins.left() - margins.right()
            def width(button):
                button.ensurePolished()             # a button that was never shown has no stylesheet padding yet
                return button.sizeHint().width() + self.header.spacing()
            order = (self.steam_button, self.google_button, self.updates_button) if self.update else \
                (self.steam_button, self.updates_button, self.google_button)      # a new release stays in sight the longest
            spare = [button for button in order if button is not None]
            self.google_button.setText("Google account")
            used = self.titles.minimumSize().width() + self.search.minimumWidth() + self.header.spacing() + \
                sum(width(button) for button in (self.sort_button, self.install_button, *spare))
            if used > room:
                used -= width(self.google_button); self.google_button.setText(""); used += width(self.google_button)
            for button in spare:
                shown = used <= room
                if not shown: used -= width(button)
                button.setVisible(shown)

        def changeEvent(self, event):
            super().changeEvent(event)
            if event.type() == QEvent.Type.WindowStateChange: self.update_hints()    # B's hint: leave full screen
            if event.type() in (QEvent.Type.ActivationChange, QEvent.Type.WindowStateChange) \
                    and self.isActiveWindow() and not self.isMinimized():
                self.refresh()
            elif event.type() in (QEvent.Type.PaletteChange, QEvent.Type.ApplicationPaletteChange) and not self.theming:
                self.theming = True; self.apply_theme(); self.theming = False

        def keyPressEvent(self, event):
            arrows = (Qt.Key.Key_Up, Qt.Key.Key_Down, Qt.Key.Key_Left, Qt.Key.Key_Right)
            if event.key() == Qt.Key.Key_Escape: self.go_back()
            elif event.key() in arrows and not self.big and not self.sheet_active():
                if application.focusWidget() is self.centralWidget(): self.focus_card()                     # nothing is selected yet
            else: super().keyPressEvent(event)

        def arrow_from(self, widget, key):
            """A key in the desktop layout on a card's button, or on the search box and the buttons at the top: Left and Right walk
            them, Down goes to the next row of cards, and Up from a card's button to its card. Right goes on into an open drawer,
            whose buttons Up and Down walk, and Left back to the card. A notice is a row between the top and the cards, and the
            developer options are one below them. Esc leaves the search box, and its search. True once handled."""
            card = widget.parentWidget()
            if widget in self.drawer_stops:
                if key == Qt.Key.Key_Left: self.leave_drawer(); return True
                if key not in (Qt.Key.Key_Up, Qt.Key.Key_Down): return False
                stops = self.drawer_buttons(); place = stops.index(widget) + (1 if key == Qt.Key.Key_Down else -1)
                stops[max(0, min(len(stops) - 1, place))].setFocus(); return True
            if key == Qt.Key.Key_Escape and widget is self.search: self.leave_search(); return True
            if widget in self.developer_stops:
                if key not in (Qt.Key.Key_Up, Qt.Key.Key_Down): return False
                stops = [stop for stop in self.developer_stops if stop.isVisible() and stop.isEnabled()]
                place = stops.index(widget) + (1 if key == Qt.Key.Key_Down else -1)
                if place < 0: self.focus_card()
                elif place < len(stops): stops[place].setFocus()
                return True
            if isinstance(card, Card): stops = card.stops()
            elif widget in self.notice_stops:
                stops = [stop for stop in self.notice_stops if stop.isVisible() and stop.isEnabled()]
                if key == Qt.Key.Key_Up: self.search.setFocus(); return True
            elif widget in self.header_stops: stops = [stop for stop in self.header_stops if stop.isVisible() and stop.isEnabled()]
            else: return False
            if key == Qt.Key.Key_Down:
                if not isinstance(card, Card): return widget in self.header_stops and self.enter_notice() or self.focus_card()
                self.move_focus(card.app["package"], 0, 1); return True
            if key == Qt.Key.Key_Up and isinstance(card, Card): card.setFocus(); return True
            step = {Qt.Key.Key_Left: -1, Qt.Key.Key_Right: 1}.get(key)
            if step is None or widget not in stops: return False
            if widget is self.search and not android_gamepad.pad_pressing(application) and (self.search.hasSelectedText()
                    or self.search.cursorPosition() != (0 if step < 0 else len(self.search.text()))): return False      # within the text
            if step > 0 and widget is stops[-1] and isinstance(card, Card) and self.enter_drawer(): return True
            stops[max(0, min(len(stops) - 1, stops.index(widget) + step))].setFocus()
            return True

        def leave_search(self):
            self.search.clear()
            if not self.focus_card(): self.centralWidget().setFocus()

        def drawer_buttons(self):
            return [button for button in self.drawer_stops if button.isVisible() and button.isEnabled()]

        def enter_drawer(self):
            """Focus the open drawer: its first button below the text, else the one that closes it. False when it is closed."""
            if not self.drawer.isVisible(): return False
            buttons = self.drawer_buttons(); buttons[min(1, len(buttons) - 1)].setFocus()
            return True

        def leave_drawer(self):
            """The focus back on the button that opens the drawer, or on the card where that button is off."""
            card = self.cards.get(self.drawer_package)
            if card is None or not card.isVisible(): self.focus_card(); return
            (card.history if isinstance(card, Card) and card.history.isEnabled() else card).setFocus(); self.reveal(card)

        def mark_cards(self, *_):
            """Outline the selected card only while the focus is on a card: not on a button, in the drawer or in a dialog. A menu
            over a card, and another program's window in front, change nothing."""
            focused = application.focusWidget()
            if self.big or focused is None or application.activePopupWidget() is not None: return
            for card in self.cards.values():
                if isinstance(card, Card): card.set_away(not isinstance(focused, Card))

        def focus_card_button(self, card):
            stops = card.stops()
            if stops: stops[0].setFocus(); self.reveal(card)

        def closeEvent(self, event):
            self.settings.setValue("geometry", self.saveGeometry())
            self.stop_jobs()
            super().closeEvent(event)

        def stop_jobs(self, grace=2.0):
            """End the commands this window started, before Qt destroys them. A QProcess destroyed while it runs emits
            `finished` from its own destructor, and the slot then reads a QProcess that is already being deleted: the
            RuntimeError is unhandled inside a slot, so PyQt aborts the process (SIGABRT) on every close that finds a
            poll in flight. The signals are cut first, so no slot runs against a half-destroyed window; the commands get
            `grace` seconds to finish (a launch hands its session over) and are killed after that."""
            jobs = list(self.jobs)
            self.jobs.clear()
            for process in jobs:
                for signal in (process.finished, process.errorOccurred):
                    try: signal.disconnect()
                    except (TypeError, RuntimeError): pass
            deadline = time.monotonic() + grace
            for process in jobs:
                if process.state() == QProcess.ProcessState.NotRunning: continue
                if not process.waitForFinished(max(1, int((deadline - time.monotonic()) * 1000))):
                    process.kill(); process.waitForFinished(2000)

        def watch_sessions(self):
            """Watch the session folders of the apps that run, and no others."""
            live = {str(Path(a["session"]["log"]).parent) for a in self.apps
                    if a["session"].get("state") in ACTIVE and a["session"].get("log")}
            watched = set(self.sessions.directories())
            if watched - live: self.sessions.removePaths(sorted(watched - live))
            if live - watched: self.sessions.addPaths(sorted(live - watched))

        def tick(self):
            """Poll the library, less often when nothing is happening and not at all when minimized."""
            # An app that runs is not a reason to ask often: its folder tells (watch_sessions), and a listing takes CPU time from it.
            busy = bool(self.pending) or any(a["session"].get("state") in ACTIVE and a["session"]["state"] != "running" for a in self.apps)
            wait = poll_wait(self.isMinimized() or not self.isVisible(), self.isActiveWindow(), busy)
            if wait is not None and not self.refreshing and time.monotonic() - self.polled >= wait: self.refresh()
            if self.big: self.clock.setText(time_of_day(time.localtime()))
            self.watch_updates()

        def sort_setting(self):
            """The setting that keeps this layout's order, and the order it starts with. Each layout remembers its own: the gamepad
            layout opens on the game played last, the grid is for finding one by name."""
            return ("sort_gamepad", "played") if self.big else ("sort", "name")

        def load_sort(self):
            self.set_sort(str(self.settings.value(*self.sort_setting())), save=False)

        def set_sort(self, mode, save=True):
            labels = dict(SORTS); setting, default = self.sort_setting()
            self.sort_mode = mode if mode in labels else default
            self.sort_button.setText("Sort: " + labels[self.sort_mode])
            for action in self.sort_group.actions(): action.setChecked(action.data() == self.sort_mode)
            if self.centralWidget() is not None: self.fit_header()      # None while the window is being built
            if save: self.settings.setValue(setting, self.sort_mode); self.render(True)

        def apply_theme(self):
            """Stylesheet and glyphs follow the palette, including a theme change while running."""
            self.setStyleSheet(make_style(theme(), self.big, self.type_growth))
            self.search_action.setIcon(glyph("search", "muted")); self.google_button.setIcon(glyph("person", "text"))
            self.install_button.setIcon(glyph("plus", "onaccent")); self.empty_install.setIcon(glyph("plus", "onaccent"))
            for card in self.cards.values(): card.art = None; card.update_app(card.app, self.pending.get(card.app["package"]))
            self.fit_header(); self.render(True)

        def activate_card(self, app):
            if card_state(app, self.pending.get(app["package"]))["enabled"]: self.act(app)

        def move_focus(self, package, dx, dy):
            if package not in self.order: return
            now = self.order.index(package); index = now + dx + dy * self.columns
            if not self.big:
                if dx > 0 and (index % self.columns == 0 or index == len(self.order)) and self.enter_drawer(): return
                if index < 0 and dy: self.enter_notice() or self.search.setFocus(); return
                # Down to a last row that is shorter than this one.
                if index >= len(self.order) and dy:
                    if now // self.columns < (len(self.order) - 1) // self.columns: index = len(self.order) - 1
                    elif self.developer_toggle.isVisible(): self.developer_toggle.setFocus(); return
            if 0 <= index < len(self.order):
                card = self.cards[self.order[index]]; card.setFocus(); self.reveal(card)

        def reveal(self, card):
            """Scroll a card into view. The row scrolls to the selected tile by itself (select)."""
            if not self.big: self.scroll.ensureWidgetVisible(card)

        def reveal_selected(self):
            """Scroll the row so that a tile's width stays free on both sides of the selected one, clear of the fade. By its two
            edges: ensureWidgetVisible keeps no margin for a widget that is already in view."""
            tile = self.cards.get(self.selected)
            if self.big and tile is not None and tile.isVisible():
                for x in (tile.x(), tile.x() + tile.width()): self.row_scroll.ensureVisible(x, 0, self.tile_side, 0)

        def build_menu(self, app):
            menu = QMenu(self); rule = card_state(app, self.pending.get(app["package"]))
            primary = menu.addAction(rule["text"]); primary.setEnabled(rule["enabled"])
            primary.triggered.connect(lambda: self.act(app))
            menu.addSeparator()
            menu.addAction("App settings…").triggered.connect(lambda: self.configure(app))
            session = menu.addAction("Last session"); session.triggered.connect(lambda: self.open_drawer(app["package"]))
            session.setEnabled(bool(app["session"].get("session_id") or app.get("error")))
            menu.addAction("Benchmarks…").triggered.connect(lambda: self.show_benchmarks(app))
            for text, folder in saved_folders(app):
                menu.addAction(text).triggered.connect(lambda _, folder=folder: self.open_path(folder))
            if self.steamos:
                from android_desktop import launchable
                if launchable(app):
                    menu.addAction("Steam shortcut…").triggered.connect(lambda: self.prepare_steam(app))
            menu.addSeparator()
            running = app["session"].get("state") in ACTIVE
            for text, command in (("Clear data…", "clear-data"), ("Uninstall…", "uninstall")):
                action = menu.addAction(text); action.setEnabled(not running)
                action.setToolTip("Stop the app first" if running else "")
                action.triggered.connect(lambda _, command=command: self.remove_app(app, command))
            return menu

        def menu_entries(self, app):
            """The card menu as sheet entries: (text, run, enabled, tone)."""
            rule = card_state(app, self.pending.get(app["package"])); running = app["session"].get("state") in ACTIVE
            from android_desktop import launchable
            return [(rule["text"], lambda: self.act(app), rule["enabled"], ""),
                    ("App settings…", lambda: self.configure(app), True, ""),
                    ("Last session", lambda: self.open_drawer(app["package"]),
                     bool(app["session"].get("session_id") or app.get("error")), ""),
                    ("Benchmarks…", lambda: self.show_benchmarks(app), True, ""),
                    *([] if android_gamepad.in_game_mode() else
                      [(text, lambda folder=folder: self.open_path(folder), True, "") for text, folder in saved_folders(app)]),
                    *([("Steam shortcut…", lambda: self.prepare_steam(app), True, "")]
                      if self.steamos and launchable(app) else []),
                    ("Clear data…", lambda: self.remove_app(app, "clear-data"), not running, ""),
                    ("Uninstall…", lambda: self.remove_app(app, "uninstall"), not running, "danger")]

        def show_benchmarks(self, app):
            """The app's recorded benchmarks (android_benchmark), the newest first."""
            found = android_benchmark.recordings(self.state / app["package"]); names = android_benchmark.versions(found)
            how = BENCHMARK_HELP
            entries = [(android_benchmark.title(r), lambda r=r: self.show_benchmark(app, r), True, "") for r in reversed(found)]
            if len(names) > 1:
                old, new = names[-2:]
                entries.insert(0, (f"Compare {old} with {new}", lambda: self.compare_benchmarks(app, old, new), True, ""))
            self.show_sheet(f"{app['label']}: benchmarks", entries + [("Close", None, True, "")],
                            how if found else "Nothing recorded yet. " + how)

        def delete_benchmark(self, parent, title, file):
            """Ask, then delete a recording's file; True once it is gone."""
            if not confirm(parent, "Delete this benchmark?", title, "Delete"): return False
            Path(file).unlink(missing_ok=True)
            return True

        def show_benchmark(self, app, recording, copied=False):
            def remove():
                if self.delete_benchmark(self, android_benchmark.title(recording), recording["file"]): self.show_benchmarks(app)
            def copy():
                application.clipboard().setText(android_benchmark.shareable(recording))
                self.show_benchmark(app, recording, copied=True)      # said here: the settings page may cover a notice
            self.show_sheet(android_benchmark.title(recording), [
                ("Back", lambda: self.show_benchmarks(app), True, ""), ("Copy results", copy, True, ""),
                *([] if android_gamepad.in_game_mode() else      # Game Mode shows no file manager
                  [("Show file", lambda: self.open_path(Path(recording["file"]).parent), True, "")]),
                ("Delete…", remove, True, "danger")],
                            "\n".join(["Results copied. You can paste them anywhere now.\n"] * copied + android_benchmark.brief(recording)))

        def compare_benchmarks(self, app, old, new):
            found = android_benchmark.recordings(self.state / app["package"])
            sides = [[r for r in found if r["bifrost"] == version] for version in (old, new)]
            if not all(sides): self.show_benchmarks(app); return
            self.show_sheet(f"Bifrost {old} against {new}", [("Back", lambda: self.show_benchmarks(app), True, "")],
                            "\n".join(android_benchmark.brief_comparison(*sides)))

        def card_menu(self, app, position, keyboard=False):
            # The gamepad layout, and a key (the keyboard's Menu key, the pad's Y), get a sheet inside this window; a popup
            # menu is a window of its own, and a mouse's context menu stays one.
            if self.big or keyboard: self.show_sheet(app["label"], self.menu_entries(app))
            else: self.build_menu(app).popup(position)

        def dropped(self, event):
            return [url.toLocalFile() for url in event.mimeData().urls() if url.isLocalFile()]

        def show_drop_hint(self):
            body = self.centralWidget(); origin = self.pages.mapTo(body, QPoint(0, 0))
            self.drop_hint.setGeometry(origin.x(), origin.y(), body.width() - origin.x() - 24, self.pages.height())
            self.drop_hint.raise_(); self.drop_hint.show()

        def dragEnterEvent(self, event):
            if installable(self.dropped(event)):
                event.acceptProposedAction(); self.show_drop_hint()

        def dragLeaveEvent(self, event):
            self.drop_hint.hide()

        def dropEvent(self, event):
            self.drop_hint.hide()
            paths = installable(self.dropped(event))
            if paths: event.acceptProposedAction(); self.install_files(paths)

        def app(self, package):
            return next((a for a in self.apps if a["package"] == package), None)

        def select(self, package):
            # The focus back on the same tile, after a menu say: a row someone scrolled stays put while the tile is in view.
            tile, bar = self.cards.get(package), self.row_scroll.horizontalScrollBar()
            stay = (package == self.selected and tile is not None and tile.x() >= bar.value()
                    and tile.x() + tile.width() <= bar.value() + self.row_scroll.viewport().width())
            self.selected = package
            for name, card in self.cards.items(): card.set_selected(name == package)
            if self.drawer.isVisible() and package != self.drawer_package: self.open_drawer(package)
            if self.big:                                 # after the layout has taken the focused tile's new size
                self.show_hero()
                if not stay: QTimer.singleShot(0, self.reveal_selected)
            self.update_hints()

        def act(self, app):
            package = app["package"]
            if card_state(app, self.pending.get(package))["action"] == "stop": return self.stop_app(app)
            if card_state(app, self.pending.get(package))["action"] == "resume":
                def resumed(code, output):
                    if code: self.show_notice(short_error(output), error=True, package=package)
                    self.refresh()
                self.command(["resume", package], resumed)
                return
            args = launch_request(app, self.trace.isChecked())
            self.pending[package] = "play"; self.render()
            def started(code, output):
                self.pending.pop(package, None)
                if code:
                    self.show_notice(f"{app['label']} didn't start: {short_error(output)}", error=True, package=package,
                                     timeout=10000 if OLDER_BROKER.search(output) else 0)
                self.refresh()
            self.command(args, started)

        def google_account(self):
            GoogleAccounts(self).exec()

        def google_request(self, listed):
            """Say which app an open Google window belongs to, while its window is up, and once which running app was
            refused one."""
            for app in listed:
                session = app["session"]
                if session.get("google_refused") and session.get("state") in ACTIVE \
                        and session.get("session_id") not in self.google_refusals:
                    self.google_refusals.add(session.get("session_id"))
                    self.show_notice(f"{app['label']} asked for your Google account, which it isn't allowed to use. To allow "
                                     "it, turn that on in its settings and start it again.")
            window = next((a for a in listed if a.get("system") and a["package"] == "com.google.android.gms"
                           and a["session"].get("state") in ACTIVE), None)
            requester = window.get("requester") if window else None
            self.google_requester = requester["label"] if isinstance(requester, dict) and requester.get("label") else None
            text = self.google_requester and f"{self.google_requester} is asking you to sign in with Google. Finish in the Google window."
            if text and self.notice_text.text() != text:
                self.show_notice(text)
            elif not text and self.notice_text.text().endswith("Finish in the Google window."):
                self.hide_notice()

        def stop_app(self, app):
            package = app["package"]
            app["session"] = dict(app["session"], stop_requested=True)
            self.pending[package] = "stop"; self.render()
            def stopped(code, output):
                self.pending.pop(package, None)
                if code: self.show_notice(f"Couldn't stop {app['label']}: {short_error(output)}", error=True, package=package)
                else:
                    try: ended = json_output(output)[0]
                    except ValueError: ended = None
                    listed = self.app(package)
                    if listed and isinstance(ended, dict): listed["session"] = ended; self.render(); self.update_drawer()
                self.refresh()
            # It returns once the app has stopped, so the card says "Stopping…" until then and Open right after.
            self.command(["stop", package, "--wait", "--json"], stopped)

        def configure(self, app):
            if not PACKAGE.fullmatch(app["package"]): return
            directory = self.state / app["package"]
            opened = load_settings(directory)
            dialog = settings_dialog(self, app, opened)
            if self.big:
                # The gamepad page is drawn inside this window, as the sheets are: a modal window of its own takes the pad's
                # keys differently and costs a round trip to the compositor before it can be seen.
                loop = QEventLoop(); dialog.finished.connect(loop.quit)
                dialog.show(); loop.exec()
                accepted = dialog.result() == QDialog.DialogCode.Accepted
            else:
                accepted = dialog.exec() == QDialog.DialogCode.Accepted
            if accepted:
                try:
                    # Apply only this dialog's edits: `asgard config` may have saved others while it was open.
                    edited = dialog.result_settings(); current = load_settings(directory)
                    for key in opened.keys() | edited.keys():
                        if key not in edited: current.pop(key, None)
                        elif edited[key] != opened.get(key): current[key] = edited[key]
                    save_settings(directory, current)
                    if current.get("google_account") != opened.get("google_account"):
                        import android_google
                        android_google.switch_saved(directory)
                    if current.get("menu_entry") != opened.get("menu_entry"):
                        import android_package
                        android_package.update_desktop(self.state, app["package"])
                    if app["session"].get("state") in ACTIVE:
                        self.show_notice(f"Settings saved. They apply the next time {app['label']} starts.", timeout=6000)
                except OSError as error:
                    self.show_notice("Couldn't save settings: " + str(error), error=True)

        def remove_app(self, app, command):
            """Ask, then clear or uninstall; True once the command was started."""
            removing = command == "uninstall"
            question = (f"Uninstall {app['label']}? Its saves and settings are deleted too." if removing else
                        f"Delete all saves and settings of {app['label']}? The app stays installed.")
            if not confirm(self, "Uninstall" if removing else "Clear data", question + "\n\nThis cannot be undone.",
                           "Uninstall" if removing else "Clear data"): return False
            package = app["package"]
            def removed(code, output):
                if code:
                    self.show_notice(f"Couldn't {'uninstall' if removing else 'clear data of'} {app['label']}: "
                                     f"{short_error(output)}", error=True)
                else:
                    self.show_notice(f"{app['label']} {'was uninstalled' if removing else 'now has no saved data'}.", timeout=6000)
                    if removing and self.drawer_package == package: self.close_drawer()
                self.refresh()
            self.command([command, "--yes", package], removed)
            return True

        def show_notice(self, text, error=False, package=None, timeout=0, action=None):
            """`action` is (button text, what it runs): a way to fix what the notice says."""
            log.log(logging.WARNING if error else logging.INFO, "notice: %s", text)
            inside = self.in_notice()
            self.notice_icon.setPixmap(glyph("alert", "danger").pixmap(ICON, ICON) if error
                                       else glyph("info", "accent").pixmap(ICON, ICON))
            self.notice_text.setText(text)
            self.notice_action_run = action[1] if action else None
            self.notice_action.setVisible(bool(action))
            if action: self.notice_action.setText(action[0])
            self.notice_details.setProperty("package", package); self.notice_details.setVisible(bool(package))
            self.notice.show()
            if inside: self.enter_notice()                        # the button that had the focus may be gone
            if timeout: self.notice_timer.start(timeout)
            else: self.notice_timer.stop()

        def drawer_app(self):
            return self.app(self.drawer_package) or {"session": {}}

        def open_drawer(self, package):
            if not package: return
            self.drawer_package, self.drawer_stamp = package, None
            if self.selected != package: self.select(package)
            self.drawer.show(); self.update_drawer(force=True); self.update_hints()

        def toggle_drawer(self, package):
            if self.drawer.isVisible() and self.drawer_package == package: self.close_drawer()
            else: self.open_drawer(package)

        def close_drawer(self):
            focused = application.focusWidget()
            if not self.big and focused is not None and self.drawer.isAncestorOf(focused): self.leave_drawer()
            self.drawer.hide(); self.drawer_package = None; self.update_hints()

        def update_drawer(self, force=False):
            if not self.drawer.isVisible(): return
            app = self.app(self.drawer_package)
            if app is None: self.close_drawer(); return
            session = app["session"]; log = session_log(session)
            try: info = Path(log).stat() if log else None
            except OSError: info = None
            stamp = drawer_stamp(session, info, self.developer_mode())
            # A growing log of a live game is rescanned at most every five seconds.
            if not force and (stamp == self.drawer_stamp or (session.get("state") in ACTIVE and self.drawer_stamp
                    and stamp[:4] == self.drawer_stamp[:4] and time.monotonic() - self.drawer_scanned < 5)):
                return
            self.drawer_stamp, self.drawer_scanned = stamp, time.monotonic()
            self.drawer_title.setText(app["label"])
            described = describe_session(session)
            parts = [f"<p><b>{html.escape(described['outcome'])}</b>"]
            if described["when"]:
                parts.append("<br>Started " + html.escape(described["when"]) +
                             (" · " + html.escape(described["duration"]) if described["duration"] else ""))
            parts.append("</p>")
            if described["advice"]: parts.append(f"<p>{html.escape(described['advice'])}</p>")
            if session.get("phase"):
                prefix = "Current step" if session.get("state") in ACTIVE else "Last step"
                parts.append(f"<p>{prefix}: {html.escape(session['phase'])}</p>")
            elif session.get("state") == "preparing":
                parts.append("<p>Preparing Android runtime or optimizing app code. The app window has not opened yet.</p>")
            if described["error"] or app.get("error"):
                parts.append(f"<p>{html.escape(str(described['error'] or app['error']))}</p>")
            if info and self.developer_mode():       # log lines help whoever fixes the crash; the report has them for that too
                try: findings = read_findings(log)
                except OSError: findings = []
                if findings:
                    parts.append("<p><b>What the log shows</b></p><ul style='margin-left: -24px'>")
                    for item in findings:
                        sources = (" — " + ", ".join(item["sources"])) if item["sources"] else ""
                        parts.append(f"<li>{html.escape(item['title'])}{html.escape(sources)}: {item['count']:,} "
                                     f"line{'s' * (item['count'] != 1)}<br><small>{html.escape(item['example'])}</small></li>")
                    parts.append("</ul>")
                    if all(item["title"] in ("Ad SDK errors", "Google Play services unavailable") for item in findings):
                        parts.append("<p><small>These errors are common and apps usually keep running. Asgard uses microG "
                                     "in place of Google Play services, and it doesn't have every feature.</small></p>")
                else:
                    parts.append("<p>No known problem signatures in the log.</p>")
            elif not info and session.get("session_id"):
                parts.append("<p>This session has no log.</p>")
            elif not info:
                parts.append("<p>This app hasn't been opened yet.</p>")
            if self.developer_mode() and session.get("session_id"):
                parts.append(f"<p><small>Session {html.escape(session['session_id'])} · PID {session.get('pid') or '—'}"
                             f" · exit {session.get('exit_code') if session.get('exit_code') is not None else '—'}</small></p>")
            self.drawer_body.setText("".join(parts))
            self.copy_report.setVisible(bool(info) and session.get("state") in FAILED)
            self.open_log.setEnabled(bool(info)); self.open_folder.setVisible(self.developer_mode() and bool(log))

        def emulator_version(self):
            try: said = subprocess.run([str(self.emu), "--version"], capture_output=True, text=True, timeout=5).stdout.split("\n")[0]
            except (OSError, subprocess.SubprocessError): said = ""
            return said.strip() or "unknown version"

        def about(self):
            import qt_binding
            from qt_binding.QtCore import qVersion
            folder = license_folder()
            version = self.emulator_version()
            newest = str(self.settings.value("updates/newest", ""))
            automatic = self.updates_automatic()
            def switch(): self.set_updates_automatic(not automatic); self.show_update(); self.about()
            self.show_sheet("About Bifrost", [
                *([("Open licenses", lambda: self.open_path(folder), True, "")] if folder and not android_gamepad.in_game_mode() else []),
                ("Tell me about new versions: " + ("on" if automatic else "off"), switch, True, ""),
                ("Close", None, True, "")],
                about_text(version.replace("bifrost-emu", "Bifrost"), release_status(version.split()[-1], newest, self.updates_checked(UPDATE_RECENT)),
                           theme()["text"].name(), qt_binding.NAME, qVersion(), folder is not None and folder.name == "licenses"))

        def copy_crash_report(self):
            app = self.drawer_app()
            try: text = crash_report(app, self.emulator_version()) if session_log(app["session"]) else None
            except OSError: text = None
            if text is None: self.show_notice("Couldn't copy a report: this session's log is gone.", error=True); return
            application.clipboard().setText(text)
            self.show_notice("Report copied. Look it over, then paste it into a new issue on Bifrost's GitHub page.", timeout=8000)

        def open_path(self, path):
            if path: QDesktopServices.openUrl(QUrl.fromLocalFile(str(path)))

        def choose(self):
            path = QFileDialog.getExistingDirectory(self, "Choose app library folder", str(self.state))
            if path:
                self.state = Path(path); self.path.setText(path); self.apps = []
                self.close_drawer(); self.render(True); self.refresh()

        def check_setup(self):
            """Ask `asgard setup --check` what this tree still lacks, and offer to fix it. Unchanged when nothing is missing."""
            def checked(code, output):
                try: status = json_output(output)[0]
                except ValueError: return          # an older Asgard without the command: say nothing
                self.setup_status = status if status.get("missing") else None
                if self.setup_status: self.offer_setup()
                elif self.notice_action_run == self.setup_asgard: self.hide_notice()
            self.command(["setup", "--check", "--json"], checked)

        def offer_setup(self):
            """The notice that says what is missing: with a button where this tree can set itself up."""
            status = self.setup_status
            titles = [item["title"] for item in status["missing"]]
            shown = ", ".join(titles[:3]) + (f" and {len(titles) - 3} more" if len(titles) > 3 else "")
            if status["can_set_up"]:
                self.show_notice(f"Asgard isn't set up yet: it still needs {shown}. Apps can't be installed or started until then.",
                                 error=True, action=("Set up…", self.setup_asgard))
            else:
                self.show_notice(f"This copy of Asgard is incomplete ({shown} missing). Install it again from the source "
                                 "checkout with: make install-asgard", error=True)

        def setup_asgard(self):
            """Download and build what is missing (`asgard setup`), after saying what that involves."""
            if self.setting_up or not self.setup_status or not self.setup_status["can_set_up"]: return
            steps = "\n".join(f"• {item['title']}: {item['why']}" for item in self.setup_status["missing"])
            if not confirm(self, "Set up Asgard",
                           "Asgard will download and build the following. This needs an internet connection and can take a "
                           "while: a full setup is about a gigabyte. It keeps what it finishes, so a failure or closing "
                           f"this window doesn't lose it, and running it again resumes.\n\n{steps}", "Set up", danger=False):
                return
            self.setting_up, self.setup_step = True, ""; self.hide_notice()
            self.progress_text.setText("Setting up Asgard…"); self.progress.show()
            def progress(line):
                text = line[3:] if line.startswith("== ") else None
                if text: self.setup_step = text
                self.progress_text.setText("Setting up Asgard: " + (self.setup_step or "starting")
                                           + ("" if text else " (" + line[:80] + ")"))
            def finished(code, output):
                self.setting_up = False; self.progress.hide()
                if code:
                    self.show_notice("Setup stopped: " + short_error(output), error=True,
                                     action=("Try again", self.check_setup))
                else:
                    self.show_notice("Asgard is set up. You can install apps now.", timeout=10000)
                    self.setup_status = None
                self.refresh()
            self.command(["setup"], finished, progress=progress)

        def install(self):
            paths, _ = QFileDialog.getOpenFileNames(self, "Install Android apps", str(Path.home()),
                "Android packages (*.apk *.apkm *.apks *.xapk *.obb);;All files (*)")
            self.install_files(paths)

        def offer_install(self, paths):
            """Ask before installing files that were opened from the desktop: one click there is easily a mistake."""
            paths = installable(paths)
            if not paths: self.show_notice("This isn't an Android package.", error=True); return
            title = f"Install {Path(paths[0]).name}?" if len(paths) == 1 else f"Install {len(paths)} files?"
            self.show_sheet(title, [("Install", lambda: self.install_files(paths), True, ""), ("Cancel", None, True, "")],
                            "" if len(paths) == 1 else ", ".join(Path(path).name for path in paths))

        def install_files(self, paths):
            """Queue packages; they install one at a time, and anything already queued keeps its place."""
            paths = sorted(installable(paths), key=is_data_file)      # a game's data files need the game
            if not paths: return
            if self.setup_status and self.install_batch is None:
                self.offer_setup(); return
            fresh = self.install_batch is None
            if fresh:
                self.install_batch = {"total": 0, "done": 0, "installed": 0, "data": 0, "failed": [], "announce": None}
                self.hide_notice()
            self.install_queue.extend(paths); self.install_batch["total"] += len(paths)
            if fresh: self.install_next()

        def install_next(self):
            batch = self.install_batch
            if not self.install_queue: return self.install_finished()
            path = self.install_queue.pop(0); name = Path(path).name; started = time.monotonic()
            data = is_data_file(path)
            title, phase = (f"Adding {name}", "copying") if data else (f"Checking {name}", "verifying signatures")
            def tick():
                position = f" ({batch['done'] + 1} of {batch['total']})" if batch["total"] > 1 else ""
                self.progress_text.setText(f"{title}{position}… {phase} ({span(time.monotonic() - started)})")
            def progress(line):
                nonlocal title, phase
                prefix = "APK progress: "
                if not line.startswith(prefix): return
                try: value = json.loads(line[len(prefix):])
                except ValueError: return
                if not isinstance(value, dict) or not isinstance(value.get("label"), str) \
                        or type(value.get("updating")) is not bool:
                    return
                label = (" ".join(value["label"].split()) or name)[:120]
                title = f"{'Updating' if value['updating'] else 'Installing'} {label}"
                phase = "unpacking"
                tick()
            ticker = QTimer(self); ticker.timeout.connect(tick); ticker.start(1000); tick(); self.progress.show()
            def installed(code, output):
                ticker.stop(); ticker.deleteLater()
                batch["done"] += 1
                if code: batch["failed"].append((name, short_error(output)))
                else:
                    batch["data" if data else "installed"] += 1
                    match = re.search(r"^Installed (\S+) ", output, re.M)
                    if match: batch["announce"] = match[1]
                self.install_next()
            self.command(["install", path, "--launcher-progress"], installed, progress=progress)

        def install_finished(self):
            batch, self.install_batch = self.install_batch, None
            self.progress.hide()
            if any("not provisioned" in error for _, error in batch["failed"]): self.check_setup()
            if batch["failed"]:
                name, error = batch["failed"][0]
                more = f" ({len(batch['failed']) - 1} more failed)" if len(batch["failed"]) > 1 else ""
                done = f"{batch['installed'] + batch['data']} of {batch['total']} installed. " if batch["total"] > 1 else ""
                self.show_notice(f"{done}Couldn't install {name}: {error}{more}", error=True)
            elif batch["installed"] > 1:
                self.show_notice(f"{batch['installed']} apps installed.", timeout=8000)
            elif batch["data"] and not batch["installed"]:
                self.show_notice("The game's data was added.", timeout=8000)
            # A lone install is announced by the first listing that contains the package.
            if batch["installed"] == 1: self.announce = batch["announce"]
            self.refresh()

    window = Library()
    backend = android_gamepad.open_backend() if pads is None else (pads or None)
    if backend: android_gamepad.connect(window, application, backend)
    elif pads is None:
        print("Asgard: gamepad control is off: " + android_gamepad.STATUS["reason"], file=sys.stderr)
        log.info("gamepad control is off: %s", android_gamepad.STATUS["reason"])
    window.apply_theme(); window.update_hints()
    return window


def show(state, fullscreen=False, *, emu=None, files=()):
    import fcntl
    state = Path(state).resolve()
    files = [os.path.abspath(path) for path in files]
    try:
        from qt_binding.QtCore import QTimer
        from qt_binding.QtNetwork import QLocalServer
        from qt_binding.QtWidgets import QApplication
    except ImportError as error:
        raise ValueError("The desktop launcher requires PySide6 or PyQt6; the CLI works without it") from error
    application = QApplication.instance() or QApplication([sys.argv[0]])
    # Ctrl-C ends the event loop. Left alone, KeyboardInterrupt is raised inside whichever timer slot runs, and PyQt aborts the
    # process (SIGABRT) on an exception in a slot. The timers keep Python running, so the handler runs promptly; it asks the
    # event loop to quit, so a Ctrl-C that arrives before the loop has started is not lost or acted on half way through startup.
    import signal
    signal.signal(signal.SIGINT, lambda *_: QTimer.singleShot(0, application.quit))
    directory = state / '.asgard'
    directory.mkdir(parents=True, exist_ok=True)
    start_log(directory, application)
    server = QLocalServer(application)
    server.setSocketOptions(QLocalServer.SocketOption.UserAccessOption)
    with (directory / 'launcher.lock').open('a+b') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if activate_existing(state, files):
            log.info("a launcher is already running: activated its window")
            return 0
        path = launcher_socket(state)
        if path.exists() or path.is_symlink():
            info = path.lstat()
            if not stat.S_ISSOCK(info.st_mode) or info.st_uid != os.getuid():
                raise ValueError('Refusing to replace foreign launcher socket')
            path.unlink()
        if not server.listen(str(path)): raise RuntimeError(server.errorString())
    window = build(state, application, emu=emu)
    # Full screen in the gamepad layout, when asked for, and in Steam's Game Mode, where a pad is all there is.
    window.fullscreen_wanted = fullscreen or window.big or android_gamepad.in_game_mode()
    window.present()
    window.check_setup()
    window.watching_updates = True; window.watch_updates()
    if files: window.offer_install(files)
    # Each accepted socket is held until it disconnects. Its wrapper and its `receive` slot refer only to each other, and
    # PyQt6 drops the slot when a garbage collection frees that pair: the request's line then never reached `receive`, and
    # a second `asgard launcher` timed out instead of bringing this window forward. PySide6 keeps the slot.
    clients = set()
    def activate():
        while server.hasPendingConnections():
            client = server.nextPendingConnection(); clients.add(client)
            def receive(client=client):
                if not client.canReadLine(): return
                word, _, rest = bytes(client.readLine(REQUEST_LIMIT)).strip().partition(b' ')
                try:
                    opened = json.loads(rest) if word == b'install' else []
                    if word not in (b'activate', b'install') or not isinstance(opened, list) or not all(isinstance(path, str) for path in opened): raise ValueError
                except (ValueError, TypeError):
                    client.abort(); return
                if window.state != state:
                    window.state = state; window.path.setText(str(state)); window.refresh()
                window.present()
                client.write(b'ok\n'); client.flush(); client.disconnectFromServer()
                if opened: window.offer_install(opened)
            client.readyRead.connect(receive)
            def gone(client=client):
                clients.discard(client); client.deleteLater()
            client.disconnected.connect(gone)
            timer = QTimer(client); timer.setSingleShot(True)
            timer.timeout.connect(client.abort); timer.start(1000)
            receive()
    server.newConnection.connect(activate)
    # Any way out of the event loop (the window closing, Ctrl-C asking it to quit) ends the window's commands while their
    # objects are still alive; Python's teardown destroys them otherwise, mid-signal.
    application.aboutToQuit.connect(window.stop_jobs)
    code = application.exec()
    log.info("launcher closed (exit %s)", code)
    return code
