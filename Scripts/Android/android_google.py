"""Google accounts for the managed Android runtime.

Sign-in is microG's own UI (GmsCore's LoginActivity: Google's embedded setup page in a
WebView), run as a session of the provisioned com.google.android.gms system app. Accounts are
stored by the guest account service in each root; this module keeps one copy of the Google accounts, with the
device registration microG made for them, under <state>/.google and imports it at launch into the root of microG's
own app and of every app switched on to use it (the google_account setting), so one sign-in serves them. Such a root
publishes its sign-in when a session changed it; a root switched off has it taken out. An app can read its root's
copy, since the account service runs in its processes.

An app that starts one of microG's Activities (Google Sign-In, the account chooser, a consent
screen) reaches the same session through ActivityRelay: the guest stages the Intent in its
cache, the relay runs that Activity as the system app's session in a window of its own, and the
result (plus the shared accounts) goes back to the app.
"""
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile
import threading
import time
from xml.etree import ElementTree

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Tools/Android"))
import android_microg
import android_settings

GMS = "com.google.android.gms"
ACCOUNT_TYPE = "com.google"
LOGIN_ACTIVITY = "org.microg.gms.auth.login.LoginActivity"
SETTINGS_ACTIVITY = "org.microg.gms.ui.SettingsActivity"
# The request an app staged for one of microG's Activities (FrameworkRemoteActivities) and what
# the session answers; the relay merges both into the app's result.json.
ACTIVITY = "data/system/users/0/bifrost-activity"
REQUEST_FILES = ("intent.bin", "caller.bin", "request.json")
RESULT_FILES = ("nested.json", "result.bin", "response.bin")
ACTIVE = ("preparing", "running", "stopping", "starting")
CLASS = re.compile(r"[A-Za-z_$][A-Za-z0-9_$.]*\Z")
SHARED = ".google"
ACCOUNTS = "data/system/users/0/bifrost-accounts.json"
# The per-app switch (android_settings). Without a saved choice only an app that already holds the account may use it.
SETTING = "google_account"
# What microG keeps in a root beside the accounts; all of it leaves a root switched off.
MICROG_DATA = tuple(f"data/{user}/0/{package}" for user in ("user", "user_de") for package in (GMS, "com.android.vending"))
# What ties an account to the device microG registered it from (its check-in identity, the
# services configuration and the account caches). Settings such as the attestation toggle
# (com.google.android.gms_preferences.xml) stay per root.
DATA = "data/user/0/" + GMS
IDENTITY = (ACCOUNTS, DATA + "/shared_prefs/checkin.xml", DATA + "/databases/gservices.db",
            DATA + "/shared_prefs/google_account_cache.xml", DATA + "/shared_prefs/common.selected_account_prefs.xml",
            DATA + "/databases/pluscontacts.db")
MARKER = "data/system/users/0/bifrost-google-import.json"
# Whether microG may create a Play Games profile for a signed-in account that has none
# (games/v1/players/me answers 404 and Games sign-in reports SIGN_IN_REQUIRED). microG's own
# setting is off; this is the user's choice for every app root, made with `google games-profile`.
GAMES_PROFILE = "games-profile.json"
GAMES_PROFILE_KEY = "game_allow_create_player"
PREFERENCES = DATA + "/shared_prefs/com.google.android.gms_preferences.xml"
GAMES_PROFILE_NOTICE = """Allowing this lets microG create a Google Play Games profile for a Google account
that has none, the first time a game signs in to Play Games with it. microG asks Google for a
gamer tag, sets the profile hidden and not discoverable, and the account then has a Play Games
profile at Google until you delete it in Play Games settings. Nothing is created unless an
account without a profile signs in to a game. It applies to every account, and every app you let use one."""


def app_directory(state):
    return Path(state) / GMS


def prepare(state, activity=LOGIN_ACTIVITY, request=None, requester=None):
    """Register the microG system app as a launchable session and choose its Activity.

    `request` is the host directory of an app's staged request for that Activity and `requester`
    the app (package and label) that asked, which Asgard shows while the window is open."""
    directory = app_directory(state)
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    from android_sessions import publish
    publish(directory / "package.json", {
        "schema_version": 1, "package": GMS, "label": "Google account", "system": True,
        "version_code": 252432034, "version_name": android_microg.VERSION, "icon": None,
        "installed_at": int(time.time()), "guest_code": "/system/priv-app/GmsCore",
        "launcher": {"kind": "managed_activity", "class": activity},
        "files": {}, "packages": [], "apk_count": 1, "arm64_library_count": 0,
        **({"request": str(request), "requester": requester} if request else {})})
    return directory


def digest(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest() if Path(path).is_file() else None


def stamp(root):
    """Content hash of what carries the sign-in, as a mapping. Of the account file only the Google accounts count:
    the rest of it is the app's own."""
    entries = google_accounts(root / ACCOUNTS)
    found = {name: digest(root / name) for name in IDENTITY if name != ACCOUNTS}
    found[ACCOUNTS] = None if entries is None else hashlib.sha256(json.dumps(entries, sort_keys=True).encode()).hexdigest()
    return found


def google_accounts(path):
    """The Google accounts saved in an account file, secrets included; None without a readable file."""
    try:
        document = json.loads(read_regular(path))
    except (OSError, ValueError):
        return None
    if not isinstance(document, dict) or document.get("version") != 1 or not isinstance(document.get("accounts"), list):
        return None
    return [entry for entry in document["accounts"] if isinstance(entry, dict) and entry.get("type") == ACCOUNT_TYPE]


def below(root, name):
    """root/name, refused when a link the guest made leads its directory elsewhere: the host rewrites and removes there."""
    path = root / name
    if os.path.realpath(path.parent) != os.path.normpath(os.path.join(os.path.realpath(root), os.path.dirname(name))):
        raise OSError(f"Refusing a redirected app directory: {path.parent}")
    return path


def set_google_accounts(path, entries, keep_others=True):
    """Make `entries` the Google accounts of the account file at `path`, keeping its other accounts unless told not to,
    under the lock the guest's account service takes (FrameworkAccountStore)."""
    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor = os.open(path.with_name(path.name + ".lock"), os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW | os.O_CLOEXEC, 0o600)
    try:
        fcntl.lockf(descriptor, fcntl.LOCK_EX)
        try:
            document = json.loads(read_regular(path))
            others = [entry for entry in document["accounts"]
                      if not (isinstance(entry, dict) and entry.get("type") == ACCOUNT_TYPE)]
            revision = int(document.get("revision", 0))
        except (OSError, ValueError, KeyError, TypeError, AttributeError):
            others, revision = [], 0
        _copy_text(path, {"version": 1, "revision": revision + 1, "accounts": (others if keep_others else []) + entries})
    finally:
        os.close(descriptor)


def holds_sign_in(root):
    """Whether an app root has a Google account in it."""
    return bool(google_accounts(root / ACCOUNTS))


def allowed(app):
    """Whether the app in directory `app` may use the device's Google sign-in: its saved switch, and without one only an
    app that already holds the account, as every app got it before there was a switch."""
    choice = android_settings.load(app).get(SETTING)
    return holds_sign_in(app / "managed/rootfs") if choice is None else choice


def withdraw(root):
    """Take the device's sign-in out of an app root that may not have it: its Google accounts and what microG keeps
    there (registration, caches, preferences). Other accounts stay, and a root that never received it is left alone."""
    root = Path(root)
    if not (root / MARKER).exists() and not holds_sign_in(root): return False
    for name in MICROG_DATA:
        path = below(root, name)
        if path.is_symlink() or path.is_file(): path.unlink()
        elif path.is_dir(): shutil.rmtree(path)
    if is_regular(root / ACCOUNTS): set_google_accounts(below(root, ACCOUNTS), [])
    below(root, MARKER).unlink(missing_ok=True)  # last: until here a failure is tried again
    return True


def prepare_session(app, root, system=False):
    """Before a session of `app`: put the sign-in into the root of microG's own app (`system`) or of an app that may use
    it, and take it out of any other. Returns whether this session shares it."""
    if not (system or allowed(app)):
        withdraw(root)
        return False
    settings = android_settings.load(app)
    if not system and settings.get(SETTING) is None:  # it had the account already: keep that as its choice
        android_settings.save(app, {**settings, SETTING: True})
    import_shared(app.parent, root)
    # The user's choice about letting microG create a Play Games profile (off until chosen).
    apply_games_profile(app.parent, root)
    return True


def switch_saved(app):
    """After an app's settings were saved: take the sign-in out of one now switched off, at once unless it is running
    (its next launch does). Returns False when it has to wait."""
    if android_settings.load(app).get(SETTING) is not False: return True
    from android_package import app_lock
    try:
        with app_lock(app, blocking=False):
            withdraw(app / "managed/rootfs")
    except ValueError:
        return False
    return True


def read_accounts(path):
    """Accounts in a store file as dictionaries without their secrets."""
    try:
        document = json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return []
    if not isinstance(document, dict) or document.get("version") != 1: return []
    return [{"name": entry["name"], "type": entry["type"], "services": entry.get("data", {}).get("services", "")}
            for entry in document.get("accounts", []) if isinstance(entry, dict)
            and isinstance(entry.get("name"), str) and isinstance(entry.get("type"), str)]


def accounts(state):
    """Google accounts of the shared copy."""
    return [entry for entry in read_accounts(Path(state) / SHARED / ACCOUNTS) if entry["type"] == ACCOUNT_TYPE]


MAX_GUEST_FILE = 16 * 1024 * 1024
PACKAGE_NAME = re.compile(r"[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z0-9_]+)+\Z")


def open_regular(path):
    """Open a guest-writable file for reading, never through a symlink and never a special file.

    Guest processes own these paths, so a symlink to a host file must not make the host read it."""
    descriptor = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    try:
        if not stat.S_ISREG(os.fstat(descriptor).st_mode) or os.fstat(descriptor).st_size > MAX_GUEST_FILE:
            raise OSError(f"Not a regular guest file: {path}")
        return os.fdopen(descriptor, "rb")
    except BaseException:
        os.close(descriptor)
        raise


def is_regular(path):
    try:
        return stat.S_ISREG(os.lstat(path).st_mode)
    except OSError:
        return False


def read_regular(path):
    with open_regular(path) as stream:
        return stream.read(MAX_GUEST_FILE + 1)


def _copy(source, target):
    target.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=target.parent, delete=False) as stream:
        pending = Path(stream.name)
        try:
            with open_regular(source) as original:
                shutil.copyfileobj(original, stream)
            stream.flush()
            os.fsync(stream.fileno())
            pending.chmod(0o600)
            pending.replace(target)
        finally:
            pending.unlink(missing_ok=True)


def import_shared(state, root):
    """Bring the shared sign-in into an app root that may use it; the root keeps its other accounts."""
    shared = Path(state) / SHARED
    entries = google_accounts(shared / ACCOUNTS)
    if entries is None: return False
    current = stamp(shared)
    marker = root / MARKER
    try:
        if json.loads(marker.read_text()) == current: return False
    except (OSError, ValueError):
        pass
    for name in IDENTITY:
        source, target = shared / name, root / name
        if name == ACCOUNTS: set_google_accounts(below(root, name), entries)
        elif source.is_file(): _copy(source, target)
        else: target.unlink(missing_ok=True)
    _copy_text(marker, current)
    return True


def _copy_text(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    # A temporary file is owner-only, as the account file this may replace must stay.
    with tempfile.NamedTemporaryFile("w", dir=path.parent, delete=False) as stream:
        pending = Path(stream.name)
        try:
            stream.write(json.dumps(value, sort_keys=True) + "\n")
            stream.flush()
            pending.replace(path)
        finally:
            pending.unlink(missing_ok=True)


def shared_directory(state):
    """The shared copy's directory, closed to other users from the start."""
    directory = Path(state) / SHARED
    directory.mkdir(mode=0o700, parents=True, exist_ok=True)
    return directory


def games_profile_allowed(state):
    """Whether the user allowed microG to create Play Games profiles (never chosen: no)."""
    try:
        document = json.loads(read_regular(Path(state) / SHARED / GAMES_PROFILE))
    except (OSError, ValueError):
        return False
    return isinstance(document, dict) and document.get("allow_create_player") is True


def set_games_profile(state, allowed):
    _copy_text(shared_directory(state) / GAMES_PROFILE, {"version": 1, "allow_create_player": bool(allowed)})


def apply_games_profile(state, root):
    """Write the user's Play Games profile choice into an app root's microG preferences.

    Runs before the root's session starts, so microG is not holding the file. A root is left
    alone until the choice was made, so microG's own settings window still works there."""
    if not is_regular(Path(state) / SHARED / GAMES_PROFILE): return False
    value = "true" if games_profile_allowed(state) else "false"
    path = root / PREFERENCES
    try:
        text = read_regular(path).decode("utf-8")
        # SharedPreferences files have no DOCTYPE; refuse one rather than expand entities.
        if "<!" in text.replace("<!--", ""): return False
        document = ElementTree.fromstring(text)
    except FileNotFoundError:
        document = ElementTree.Element("map")
    except (OSError, ValueError, ElementTree.ParseError):
        return False
    if document.tag != "map": return False
    entry = next((e for e in document if e.tag == "boolean" and e.get("name") == GAMES_PROFILE_KEY), None)
    if entry is None:
        entry = ElementTree.SubElement(document, "boolean", name=GAMES_PROFILE_KEY)
    elif entry.get("value") == value: return False
    entry.set("value", value)
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as stream:
        pending = Path(stream.name)
        try:
            stream.write(ElementTree.tostring(document, encoding="utf-8", xml_declaration=True))
            stream.flush()
            os.fsync(stream.fileno())
            pending.chmod(0o600)
            pending.replace(path)
        finally:
            pending.unlink(missing_ok=True)
    return True


def publish_shared(state, root):
    """Publish a root's sign-in if its session changed it. Only Google accounts are shared."""
    current = stamp(root)
    marker = root / MARKER
    try:
        imported = json.loads(marker.read_text())
    except (OSError, ValueError):
        imported = None
    if imported == current: return False
    entries = google_accounts(root / ACCOUNTS)
    # Nothing was brought in and nothing signed in here: there is nothing to sign out of either.
    if entries is None or (imported is None and not entries): return False
    shared = shared_directory(state)
    for name in IDENTITY:
        if name == ACCOUNTS: set_google_accounts(shared / name, entries, keep_others=False)
        elif (root / name).is_file(): _copy(root / name, shared / name)
        else: (shared / name).unlink(missing_ok=True)
    _copy_text(marker, stamp(shared))
    return True


def remove(state, name, account_type=ACCOUNT_TYPE):
    """Remove an account from the shared copy; app roots drop it at their next launch."""
    path = Path(state) / SHARED / ACCOUNTS
    document = json.loads(path.read_text())
    kept = [entry for entry in document["accounts"] if (entry["name"], entry["type"]) != (name, account_type)]
    if len(kept) == len(document["accounts"]): raise ValueError("No such account: " + name)
    document["accounts"] = kept
    document["revision"] = document.get("revision", 0) + 1
    _copy_text(path, document)
    return True


def stage_request(root, request):
    """Put an app's request in the system app's root, or clear a stale one (request is None)."""
    staged = root / ACTIVITY
    shutil.rmtree(staged, ignore_errors=True)
    if request is None: return
    staged.mkdir(parents=True)
    for name in REQUEST_FILES: _copy(Path(request) / name, staged / name)


def finish_request(root, request):
    """Hand the session's answer back to the request directory; `done` is written last."""
    staged, request = root / ACTIVITY, Path(request)
    for name in RESULT_FILES:
        if is_regular(staged / name): _copy(staged / name, request / name)
    shutil.rmtree(staged, ignore_errors=True)
    # The request directory is the app's: replace, never write through, what it may have put at `done`.
    (request / "done").unlink(missing_ok=True)
    os.close(os.open(request / "done", os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600))


class ActivityCompletion:
    """Publish a remote Activity's answer before its service VM exits, once only."""

    def __init__(self, state, root, request):
        self.state, self.root, self.request = Path(state), Path(root), Path(request)
        self.lock, self.finished = threading.Lock(), False

    def __call__(self):
        with self.lock:
            if not self.finished:
                publish_shared(self.state, self.root)
                finish_request(self.root, self.request)
                self.finished = True
        return dict(finished=True)


def session_options(emu, emu_args, no_jit, window_plugin):
    """The `android_package.py run` options that start a session like the one being supervised."""
    options, arguments = ["--emu", str(emu)], list(emu_args)
    for index, argument in enumerate(arguments):
        if argument == "--android-binder-broker": options += ["--binder-broker", arguments[index + 1]]
        elif argument.startswith(("--window-stats", "--no-window-stats")): options.append(argument)
    if no_jit: options.append("--no-jit")
    if window_plugin: options += ["--android-window-plugin", str(window_plugin)]
    return options


def alive(pid):
    try:
        return Path(f"/proc/{pid}/stat").read_text().rsplit(")", 1)[1].split()[0] != "Z"
    except (OSError, IndexError):
        return False


class ActivityRelay:
    """Runs the microG Activities that an app's guest asks for, one window each."""

    def __init__(self, state, root, options, refuse=None):
        """`refuse` is given for an app that may not use the Google account: it reports a request instead of opening a
        window, which would run with the account and answer the app."""
        self.state, self.root, self.options, self.refuse = Path(state), Path(root).resolve(), list(options), refuse
        self.stopped, self.threads, self.lock = threading.Event(), [], threading.Lock()
        self.last = None  # supervisor PID of the last session this relay started

    def request(self, guest_path):
        """The staged request directory under the app's root, or an error."""
        path = (self.root / str(guest_path).lstrip("/")).resolve()
        cache = path.parent
        if (cache.name != "google-activity" or not re.fullmatch(r"[0-9a-f]{32}", path.name)
                or cache.parent.parent.parent != self.root / "data/user/0"
                or not all(is_regular(path / name) for name in REQUEST_FILES)):
            raise ValueError("Invalid activity request")
        return path

    def start(self, guest_path):
        directory = self.request(guest_path)
        thread = threading.Thread(target=self.run, args=(directory,), name="AsgardGoogleActivity", daemon=True)
        with self.lock:
            if self.stopped.is_set(): raise RuntimeError("Activity relay is closed")
            self.threads = [item for item in self.threads if item.is_alive()] + [thread]
        thread.start()
        return dict(accepted=True)

    def run(self, directory):
        result = {"resultCode": 0, "response": "none"}
        try:
            request = json.loads(read_regular(directory / "request.json"))
            package, _, name = request["component"].partition("/")
            if package != GMS or not CLASS.match(name): raise ValueError("Not a Play services Activity")
            if self.refuse:
                self.refuse()
                raise PermissionError("This app is not allowed to use the Google account (setting google_account)")
            self.session(directory, name)
            nested = directory / "nested.json"
            if is_regular(nested): result.update(json.loads(read_regular(nested)))
            else: result["error"] = "The Google window ended without a result"
            # The window's session published its accounts: bring them into this app's root.
            result["changed"] = import_shared(self.state, self.root)
        except Exception as error:  # The guest waits for result.json: always answer.
            result["error"] = str(error) or type(error).__name__
        from android_sessions import publish
        publish(directory / "result.json", result)

    def requester(self, directory):
        """The package and label of the app whose request this is."""
        package = json.loads(read_regular(directory / "request.json"))["caller"].partition("/")[0]
        if not PACKAGE_NAME.match(package): raise ValueError("Invalid requesting package")
        try:
            label = json.loads(read_regular(self.state / package / "package.json")).get("label")
        except (OSError, ValueError):
            label = None
        return {"package": package, "label": label if isinstance(label, str) and label else package}

    def session(self, directory, activity):
        import android_package
        from android_sessions import control
        app = app_directory(self.state)
        # The result is returned as soon as the window closes; that session is still shutting down
        # and holds the app lock.
        deadline = time.monotonic() + 30
        while self.last is not None and alive(self.last) and time.monotonic() < deadline: time.sleep(.1)
        if control(app).get("state") in ACTIVE: raise RuntimeError("A Google window is already open")
        prepare(self.state, activity, directory, self.requester(directory))
        # This process carries the game's saved settings. The Google window keeps its own size: it must not save over the game's.
        environment = {k: v for k, v in os.environ.items() if k not in android_settings.WINDOW_ENVIRONMENT}
        # microG's sign-in consent screen (signin_confirm.xml) paints a white card but takes its text colours from the
        # system theme, so at night the text all but vanishes. The Google window opens light unless a theme is fixed.
        if not environment.get("BIFROST_ANDROID_THEME"): environment["BIFROST_ANDROID_THEME"] = "light"
        started = android_package.start_background(GMS, self.state, self.options, environment)
        pid, stopping, ended = started.get("supervisor_pid"), False, None
        self.last = pid
        while True:
            if is_regular(directory / "done"): return
            if self.stopped.is_set() and not stopping:
                control(app, "stop")
                stopping = True
            live = control(app)
            if (live.get("session_id") == started.get("session_id") and live.get("state") in ACTIVE) \
                    or (pid and alive(pid)):
                ended = None
            elif ended is None:
                ended = time.monotonic()
            elif time.monotonic() - ended > 2:
                raise RuntimeError("The Google window ended without finishing (see the Asgard session log)")
            time.sleep(.2)

    def close(self):
        self.stopped.set()
        with self.lock: threads = list(self.threads)
        for thread in threads: thread.join(timeout=15)
