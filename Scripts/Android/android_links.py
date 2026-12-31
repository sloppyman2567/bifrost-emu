"""Links the desktop hands back to a running Android app, such as the end of a sign-in in the browser.

An app names the link schemes it answers in its manifest (`mygame://`). On a phone the browser gives such a link to the app; here one
hidden desktop entry takes the schemes of every installed app and passes a link to `asgard open-link`, which gives it to the running
app. The app's own intent filters then choose the Activity (FrameworkActivities.openLink).

Schemes of the web, of files and of well-known desktop programs are never taken, nor one that another program's desktop entry names:
without a default the desktop would pick either. The user's default programs are not changed: a scheme that already has one keeps it. A link can carry a sign-in code, so it is never printed."""
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

import android_desktop
import android_preflight as preflight
from android_sessions import control

ENTRY = "bifrost-app-links.desktop"
CACHE = "link-schemes.json"
MAX_LINK = 8192
SCHEME = re.compile(r"[a-z][a-z0-9+.-]{0,63}")
LINK = re.compile(r"([A-Za-z][A-Za-z0-9+.-]{0,63}):[\x21-\x7e]+")
RESERVED = frozenset("""about android-app apt blob chrome content data facetime file ftp geo http https intent irc ircs javascript
    magnet mailto market news nfs package rtsp sftp sip sips skype slack sms smb smsto ssh steam tel telnet tg vbscript view-source
    vnc webcal ws wss xmpp""".split())


def checked(url):
    """The scheme of a link an app may be given; ValueError for anything else."""
    match = LINK.fullmatch(url) if isinstance(url, str) and len(url) <= MAX_LINK else None
    if match is None or match[1].lower() in RESERVED:
        raise ValueError("This is not a link to an app")
    return match[1].lower()


def manifest_schemes(manifest):
    """Schemes a browser may open the app with: BROWSABLE filters for VIEW on exported Activities. Android compares schemes
    with their case, and a browser sends them in lower case, so one with capitals never matches."""
    found = set()
    for application in manifest["children"]:
        if application["tag"] != "application": continue
        for component in application["children"]:
            if component["tag"] not in ("activity", "activity-alias") or component["attributes"].get("exported") != "true": continue
            for intent in component["children"]:
                if intent["tag"] != "intent-filter": continue
                names = {(node["tag"], node["attributes"].get("name")) for node in intent["children"]}
                if not {("action", "android.intent.action.VIEW"), ("category", "android.intent.category.BROWSABLE"),
                        ("category", "android.intent.category.DEFAULT")} <= names: continue
                found.update(node["attributes"].get("scheme", "") for node in intent["children"] if node["tag"] == "data")
    return sorted(scheme for scheme in found if SCHEME.fullmatch(scheme) and scheme not in RESERVED)


def app_schemes(app, aapt2=None):
    """An installed app's schemes, read from its manifest once per installed version. Without aapt2: only what was read before."""
    try:
        metadata = json.loads((app / "package.json").read_text())
        if metadata.get("system"): return []
        cache, version = app / CACHE, metadata["guest_code"]
        try:
            saved = json.loads(cache.read_text())
            if saved["version"] == version: return [x for x in saved["schemes"] if SCHEME.fullmatch(x) and x not in RESERVED]
        except (OSError, ValueError, KeyError, TypeError): pass
        if aapt2 is None: return []
        base = app / "rootfs" / version.lstrip("/") / "base.apk"
        schemes = manifest_schemes(preflight.xmltree_nodes(preflight.run(
            [str(aapt2), "dump", "xmltree", "--file", "AndroidManifest.xml", str(base)])))
        with android_desktop.staging_file(cache) as temporary:
            temporary.write_text(json.dumps({"version": version, "schemes": schemes}) + "\n")
            temporary.replace(cache)
        return schemes
    except (OSError, ValueError, KeyError, TypeError, AttributeError, subprocess.SubprocessError):
        return []


def apps(state):
    return [app for app in sorted(Path(state).iterdir()) if android_desktop.PACKAGE.fullmatch(app.name)
            and (app / "package.json").is_file()] if Path(state).is_dir() else []


def entry_path():
    return android_desktop.applications_dir() / ENTRY


def owner_line(state):
    return "X-Asgard-State=" + android_desktop.escape_value(str(Path(state).resolve()))


def current_entry(path):
    try: return path.read_text(encoding="utf-8")
    except FileNotFoundError: return None


def remove(state):
    """Take this library's entry away; one of another library, or the user's own, stays."""
    path = entry_path()
    if not path.is_symlink() and owner_line(state) in (current_entry(path) or "").splitlines():
        path.unlink()
        refresh(path.parent)


def taken_elsewhere():
    """Schemes that other programs' desktop entries handle, in every folder the desktop reads. An entry of the user's hides one of
    the same name in a system folder."""
    shared = os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    folders = [android_desktop.applications_dir()] + [Path(x) / "applications" for x in shared.split(":") if x.startswith("/")]
    taken, seen = set(), {ENTRY}
    for folder in folders:
        for path in folder.rglob("*.desktop") if folder.is_dir() else ():
            name = "-".join(path.relative_to(folder).parts)   # its desktop file ID
            if name in seen: continue
            seen.add(name)
            try: text = path.read_text(encoding="utf-8", errors="replace")
            except OSError: continue
            for line in text.splitlines():
                if line.startswith("MimeType"):
                    taken.update(scheme.lower() for scheme in re.findall(r"x-scheme-handler/([^;\s]+)", line))
    return taken


def register(state, aapt2):
    """Keep the desktop entry in step with the installed apps. Its path, or None when there is none of ours."""
    schemes = {scheme for app in apps(state) for scheme in app_schemes(app, aapt2)}
    schemes = sorted(schemes - taken_elsewhere()) if schemes else []
    if not schemes:
        remove(state)
        return None
    path, owner = entry_path(), owner_line(state)
    current = current_entry(path)
    if path.is_symlink() or current is not None and owner not in current.splitlines(): return None
    command = " ".join(android_desktop.exec_argument(part) for part in (
        sys.executable, str(Path(__file__).resolve().with_name("asgard.py")), "--state-root", str(Path(state).resolve()), "open-link"))
    text = ("[Desktop Entry]\nType=Application\nVersion=1.5\nName=Android app on Bifrost\n"
            "Comment=Hands a link back to the Android app it belongs to\n"
            f"Exec={command} %u\nTerminal=false\nNoDisplay=true\n"
            f"MimeType={''.join(f'x-scheme-handler/{scheme};' for scheme in schemes)}\n{owner}\n")
    if text != current:
        path.parent.mkdir(parents=True, exist_ok=True)
        with android_desktop.staging_file(path) as temporary:
            temporary.write_text(text, encoding="utf-8")
            temporary.replace(path)
        refresh(path.parent)
    return path


def refresh(directory):
    """Tell the desktop's list of programs per link type, which some desktops read instead of the entries."""
    program = shutil.which("update-desktop-database")
    if program is None: return
    try: subprocess.run([program, "-q", str(directory)], stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                        stderr=subprocess.DEVNULL, timeout=20)
    except (OSError, subprocess.SubprocessError): pass


def open_link(state, url):
    """Give a link to the running app that declares its scheme; of several, the one that opened the browser last."""
    scheme = checked(url)
    running = []
    for app in apps(state):
        if scheme in app_schemes(app) and (session := control(app)).get("state") == "running":
            running.append((session.get("browser_opened_at") or 0, app))
    if not running: raise ValueError(f"No running app opens {scheme} links. Start the app, then try again from there.")
    running.sort(key=lambda item: item[0])
    if len(running) > 1 and not running[-1][0]:
        raise ValueError(f"Several running apps open {scheme} links. Close all but the one this link is for.")
    app = running[-1][1]
    reply = control(app, "open_link", url=url)
    if reply.get("error") or reply.get("state") != "running":
        raise ValueError(reply.get("error") or "The app is no longer running")
    return app.name
