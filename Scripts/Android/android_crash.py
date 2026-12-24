"""Why an Android app's run crashed, read from the end of its log, and a report of it a person can send.

An uncaught error ends a run one of two ways: Bifrost's launcher prints it on the main thread and leaves with status 1, or
Android's own handler logs a "FATAL EXCEPTION". An app prints errors it has dealt with too, so only a trace directly before
the exit counts."""
import os
from pathlib import Path
import platform
import re

LOGCAT = re.compile(r"^\d\d-\d\d \d\d:\d\d:\d\d\.\d+\s+\d+\s+\d+\s+[VDIWEF]\s+")
EXIT = re.compile(r"System\.exit called, status: [1-9]|VM exiting with result code [1-9]")
ERROR = re.compile(r"(?:Caused by: )?((?:[A-Za-z_$][\w$]*\.)+[A-Z][\w$]*)(?:: (.*))?$")
FATAL = re.compile(r"\sE AndroidRuntime: FATAL EXCEPTION")
FATAL_LINE = re.compile(r"\sE AndroidRuntime: (.*)$")
TRACE = ("\tat ", "\t... ", "Caused by: ")
LAUNCHER = "\tat ManagedLauncher.main("
NEAR_EXIT = 10      # lines of other threads that may come between the trace and the exit
MAX_TRACE = 3000    # lines of a trace; a stack overflow's is a thousand

# What an app tried to do, by the Android service that lacks the call ("<service>.<method>") ...
SERVICES = {
    "package": "read details about installed apps", "activity_task": "open or change a screen",
    "activity_client": "open or change a screen", "window": "use a window feature", "notification": "show a message",
    "audio": "control the sound", "media_session": "use media controls", "appops": "check a permission",
    "permissionmgr": "check a permission", "clipboard": "use the clipboard", "input_method": "use the keyboard",
    "location": "read the location", "alarm": "set a timer", "jobscheduler": "plan background work",
    "wifi": "read Wi-Fi details", "connectivity": "read network details", "phone": "read phone details",
    "uri_grants": "check its access to a file",
}
# ... or by the Intent action no Activity answers.
ACTIONS = {
    "android.provider.action.PICK_IMAGES": "pick a photo", "android.intent.action.GET_CONTENT": "pick a file",
    "android.intent.action.OPEN_DOCUMENT": "pick a file", "android.intent.action.PICK": "pick something from another app",
    "android.intent.action.OPEN_DOCUMENT_TREE": "choose a folder", "android.intent.action.CREATE_DOCUMENT": "save a file",
    "android.media.action.IMAGE_CAPTURE": "take a photo", "android.media.action.VIDEO_CAPTURE": "record a video",
    "android.intent.action.SEND": "share something with another app", "android.intent.action.VIEW": "open a link or a file",
    "android.speech.action.RECOGNIZE_SPEECH": "listen to speech",
}
UNSUPPORTED = re.compile(r"([a-z][a-z_]*)\.(\w+)")
NO_ACTIVITY = re.compile(r"No Activity found to handle Intent \{ (?:act=(\S+))?")
# A system service that was never there: its Binder interface (IUriGrantsManager) or its manager (AppWidgetManager) is null.
NO_SERVICE = re.compile(r"method '\S+ (?:com\.)?android\.[\w.]*?\.(?:I(?=[A-Z]))?(\w+Manager|\w+Service)\.(\w+)\(.*' on a null object")


def uncaught(lines):
    """The trace of the uncaught error that ended the run, outermost first, or None."""
    end = next((i for i in range(len(lines) - 1, max(-1, len(lines) - 200), -1) if EXIT.search(lines[i])), None)
    if end is not None:
        while end and EXIT.search(lines[end - 1]): end -= 1
        last = next((i for i in range(end - 1, max(-1, end - 1 - NEAR_EXIT), -1) if lines[i].startswith(TRACE)), None)
        main = None if last is None else next((i for i in range(last, max(-1, last - MAX_TRACE), -1) if lines[i].startswith(LAUNCHER)), None)
        first = None if main is None else next((i for i in range(main, max(-1, main - MAX_TRACE), -1)
                                               if not lines[i].startswith(TRACE) and ERROR.match(lines[i])), None)
        if first is not None:
            return [lines[first]] + [line for line in lines[first + 1:last + 1] if line.startswith(TRACE)]
    fatal = next((i for i in range(len(lines) - 1, -1, -1) if FATAL.search(lines[i])), None)
    if fatal is None: return None
    trace = []
    for line in lines[fatal + 1:fatal + 1 + MAX_TRACE]:
        found = FATAL_LINE.search(line)
        if not found: continue
        if FATAL.search(line): break
        if not found[1].startswith("Process: "): trace.append(found[1])
    return trace or None


def root_error(trace):
    """(class, message, first frame) of the error at the bottom of a trace: the wrappers above it say nothing."""
    at = max((i for i, line in enumerate(trace) if i == 0 or line.startswith("Caused by: ") and ERROR.match(line)), default=0)
    found = ERROR.match(trace[at])
    frame = next((line[4:] for line in trace[at + 1:] if line.startswith("\tat ")), "")
    return (found[1], found[2] or "", frame) if found else (trace[at], "", frame)


def missing_feature(trace):
    """What the app tried to do that Bifrost can't, as the end of "The app tried to ...", or None for any other error."""
    name, message, frame = root_error(trace)
    if name == "java.lang.UnsupportedOperationException" and frame.startswith(("Framework", "ManagedLauncher")):
        if found := UNSUPPORTED.match(message):
            return f"{SERVICES.get(found[1], 'use an Android feature')} ({found[0]})"
    if name == "android.content.ActivityNotFoundException" and (found := NO_ACTIVITY.search(message)):
        action = found[1] or ""
        return ACTIONS.get(action) or "open another app's screen" + (f" ({action})" if action else "")
    if name == "java.lang.NullPointerException" and (found := NO_SERVICE.search(message)):
        return f"use an Android service ({found[1]}.{found[2]})"
    return None


def finding(lines):
    """The crash as a log finding (android_launcher.log_findings) with `what` happened and what to do `next`, or None."""
    trace = uncaught(lines)
    if trace is None: return None
    name, message, _ = root_error(trace)
    error = private(name.rsplit(".", 1)[-1] + (": " + message if message else ""))
    if len(error) > 160: error = error[:159] + "…"
    crash = {"count": 1, "example": error, "sources": []}
    if missing := missing_feature(trace):
        return {**crash, "key": "missing", "title": "Something Bifrost can't do yet",
                "what": f"The app tried to {missing}, and Bifrost can't do that yet.",
                "next": "Trying again won't help. Copy the report and send it in, so it can be added."}
    return {**crash, "key": "java", "title": "Error the app didn't handle", "what": f"The app hit an error it didn't handle: {error}",
            "next": "Try again; if it keeps happening, copy the report and send it in."}


def private(text, home=None):
    """`text` without what names its owner: the home folder and user name, mail and web addresses, and long tokens."""
    home = str(home or Path.home())
    text = re.sub(r"/home/[^/\s'\"]+", "~", text.replace(home, "~"))
    user = Path(home).name
    if len(user) > 2: text = re.sub(rf"\b{re.escape(user)}\b", "<user>", text)
    text = re.sub(r"[\w.+-]+@[\w-]+(?:\.[\w-]+)+", "<mail>", text)
    text = re.sub(r"\b(https?://)[^\s'\"),\]}]+", r"\1…", text)
    text = re.sub(r"(\bcontent://[^/\s'\"]+)/[^\s'\"),\]}]+", r"\1/…", text)
    text = re.sub(r"((?:resolve host|connect to) [\"/]?)[\w.-]+", r"\1<host>", text)
    return re.sub(r"(?=[\w+/=-]*\d)(?=[\w+/=-]*[A-Za-z])[\w+/=-]{32,}", "<removed>", text)


# A native crash has no Java trace; these lines say where it was. Never quote other lines: a log also holds the text of
# the app's windows.
NATIVE = re.compile(r"^\[(?:crash|host-fault|fault)\] |^\[bifrost-emu\] |Fatal signal \d+|\sF (?:libc|DEBUG|app_process64)\s*:|CANNOT LINK EXECUTABLE")


def system():
    try: name = platform.freedesktop_os_release().get("PRETTY_NAME", "Linux")
    except (OSError, AttributeError): name = "Linux"
    session = os.environ.get("XDG_SESSION_TYPE", "")
    return ", ".join(part for part in (name, "kernel " + platform.release(), os.environ.get("XDG_CURRENT_DESKTOP", ""), session) if part)


def contents(path):
    try: return Path(path).read_text(errors="replace").strip()
    except OSError: return ""


def processor(root="/"):
    found = re.search(r"^model name\s*:\s*(.+)$", contents(Path(root, "proc/cpuinfo")), re.M)
    return found[1] if found else ""


VENDORS = {"1002": "AMD", "10de": "NVIDIA", "8086": "Intel"}


def card_name(vendor, device, root="/"):
    """A PCI graphics card's name from the system's hardware list, or its ids where that list is missing."""
    ids = next((text for name in ("hwdata", "misc") if (text := contents(Path(root, "usr/share", name, "pci.ids")))), "")
    section = re.search(rf"^{vendor}  (.+)\n((?:[\t#].*\n?)*)", ids, re.M)
    model = section and re.search(rf"^\t{device}  (.+)$", section[2], re.M)
    maker = VENDORS.get(vendor) or (section[1] if section else "")
    return " ".join(part for part in (maker, model[1] if model else "", f"({vendor}:{device})") if part)


def graphics(root="/"):
    """Every graphics card with its kernel driver, then the version of the driver's user side: Mesa's, or NVIDIA's own."""
    cards = []
    for card in sorted(Path(root, "sys/class/drm").glob("card*")):
        if not re.fullmatch(r"card\d+", card.name): continue        # card1-DP-1 is a connector
        values = dict(line.split("=", 1) for line in contents(card / "device/uevent").splitlines() if "=" in line)
        vendor, _, device = values.get("PCI_ID", "").lower().partition(":")
        name = card_name(vendor, device, root) if device else ""
        cards.append(", ".join(part for part in (name, values.get("DRIVER")) if part))
    mesa = {found[1] for folder in ("lib64", "lib", "lib/x86_64-linux-gnu") for path in Path(root, "usr", folder).glob("libgallium-*.so")
            if (found := re.match(r"libgallium-(\d[\d.]*\d)", path.name))}
    nvidia = contents(Path(root, "sys/module/nvidia/version"))
    return "; ".join([card for card in cards if card] + [f"Mesa {version}" for version in sorted(mesa)] + ([f"NVIDIA {nvidia}"] if nvidia else []))


def report(app, outcome, duration, exit_code, lines, version, device=()):
    """A Markdown report of a run that went wrong, for an issue or a chat. `device`: android_settings.device_facts of that run."""
    trace = uncaught(lines) or [line for line in lines if NATIVE.search(line)][-25:]
    if len(trace) > 60: trace = trace[:40] + [f"... {len(trace) - 60} more lines ..."] + trace[-20:]
    facts = [("App", f"{app['label']} {app.get('version') or ''}".strip() + f" ({app['package']})"), ("What happened", outcome),
             ("Details", (finding(lines) or {}).get("what")),
             ("Ran for", (duration or "unknown") + (f", exit status {exit_code}" if exit_code is not None else "")),
             ("Bifrost", version), *device, ("System", system()), ("CPU", processor()), ("Graphics", graphics())]
    text = "**Bifrost crash report**\n\n" + "\n".join(f"- {name}: {value}" for name, value in facts if value) + "\n"
    if trace: text += "\n```text\n" + "\n".join(line.replace("```", "'''")[:300] for line in trace) + "\n```\n"
    return private(text)
