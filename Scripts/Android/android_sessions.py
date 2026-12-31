"""Per-app process supervision and authenticated local launcher control."""
import fcntl
import hmac
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid


def process_result(pid):
    # Observe without reaping: retaining the leader PID prevents it being
    # reused while we terminate its process group and remaining descendants.
    result = os.waitid(os.P_PID, pid, os.WEXITED | os.WNOHANG | os.WNOWAIT)
    if result is None: return None
    return result.si_status if result.si_code == os.CLD_EXITED else 128 + result.si_status


def become_subreaper():
    """Orphans of this process's descendants come to us, not to the desktop's manager, so processes an app
    started that left its process group (a forked helper that called setsid) can be found and ended."""
    try:
        import ctypes
        ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0)  # PR_SET_CHILD_SUBREAPER
    except (OSError, AttributeError):
        pass


# The application id a desktop's process monitor reads from a cgroup name, as KDE's libksysguard parses it
# (processcore/cgroup.cpp) for systemd's XDG unit names: app[-<launcher>]-<AppID>-<RANDOM>.scope and
# app[-<launcher>]-<AppID>[@<RANDOM>].service (systemd docs/DESKTOP_ENVIRONMENTS.md).
APP_UNIT = re.compile(r"(?:apps|app|flatpak|dbus)-(?:[^-]*-)?([^-]+(?=-.*\.scope)|[^@]+(?=(?:@.*)?\.service|\.slice))")


def unit_escape(text):
    """systemd.unit(5) escaping of a unit-name part: bytes outside [A-Za-z0-9:_.], and a leading '.', become \\xNN."""
    return "".join(c if c.isascii() and (c.isalnum() or c in ":_.") and (i or c != ".")
                   else "".join(f"\\x{byte:02x}" for byte in c.encode()) for i, c in enumerate(text))


def unit_unescape(text):
    return re.sub(r"\\x([0-9a-fA-F]{2})", lambda match: chr(int(match.group(1), 16)), text)


def own_cgroup():
    """This process's cgroup path: the unified hierarchy's, or systemd's named v1 hierarchy's."""
    try:
        lines = Path("/proc/self/cgroup").read_text().splitlines()
    except OSError:
        return None
    paths = dict(line.split(":", 2)[1:] for line in lines if line.count(":") >= 2)
    return paths.get("") or paths.get("name=systemd")


def app_scope_name(cgroup, app_id, random):
    """The unit to move into, or None. Only a process inside another application's unit moves (the library window
    that launched it, a terminal tab): a monitor lists it under that application. One already in its own app's
    unit, or in a unit that is not an application's (a `systemd-run` scope that caps its memory, a login session),
    stays where it was put."""
    for part in reversed((cgroup or "").split("/")):
        found = APP_UNIT.search(part)
        if found:
            return None if unit_unescape(found.group(1)) == app_id else f"app-{unit_escape(app_id)}-{random}.scope"
    return None


def enter_app_scope(app_id, random):
    """Move this process into its own transient systemd user scope, named for the app's desktop entry, before it
    starts any child, so the app and its helpers show as that app in a process monitor instead of under the window
    that launched them. A host without a systemd user manager or busctl keeps the process where it is."""
    unit = app_scope_name(own_cgroup(), app_id, random)
    busctl = shutil.which("busctl")
    if unit is None or busctl is None:
        return None
    try:
        subprocess.run([busctl, "--user", "--quiet", "call", "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
                        "org.freedesktop.systemd1.Manager", "StartTransientUnit", "ssa(sv)a(sa(sv))", unit, "fail",
                        "2", "PIDs", "au", "1", str(os.getpid()), "CollectMode", "s", "inactive-or-failed", "0"],
                       check=True, capture_output=True, timeout=5)
    except (OSError, subprocess.SubprocessError) as error:
        detail = getattr(error, "stderr", b"") or b""
        print("Own process group: not available (" + (detail.decode(errors="replace").strip() or str(error)) + ")",
              flush=True)
        return None
    # The call returns once the job is queued; children must start inside the scope.
    deadline = time.monotonic() + 2
    while time.monotonic() < deadline:
        if (own_cgroup() or "").endswith("/" + unit):
            return unit
        time.sleep(0.01)
    print("Own process group: " + unit + " did not take this process within 2 s", flush=True)
    return None


def end_orphans(program):
    """Kill and reap the children of this process that run `program`: what a closed app's group kill missed."""
    me, found = os.getpid(), []
    for entry in os.listdir("/proc"):
        if not entry.isdigit(): continue
        try:
            stat = Path(f"/proc/{entry}/stat").read_text()
            if int(stat[stat.rfind(")") + 2:].split()[1]) != me: continue
            words = Path(f"/proc/{entry}/cmdline").read_bytes().split(b"\0")
        except (OSError, ValueError, IndexError): continue
        if words and words[0] == os.fsencode(program):
            found.append(int(entry))
    for pid in found:
        try: os.kill(pid, signal.SIGKILL)
        except ProcessLookupError: pass
    deadline = time.monotonic() + 3
    for pid in found:
        while time.monotonic() < deadline:
            try:
                if os.waitpid(pid, os.WNOHANG)[0]: break
            except ChildProcessError: break
            time.sleep(0.02)
    return found


def terminate_group(child, program=None):
    try: os.killpg(child.pid, signal.SIGTERM)
    except ProcessLookupError: pass
    deadline = time.monotonic() + 5
    while process_result(child.pid) is None and time.monotonic() < deadline:
        time.sleep(0.05)
    try: os.killpg(child.pid, signal.SIGKILL)
    except ProcessLookupError: pass
    child.wait()
    if program: end_orphans(program)


# Keep a sizeable diagnostic tail in the existing filename, without an archive
# that can itself grow. Direct writers (logd) and subprocess pipes share this sink.
APP_LOG_LIMIT = 16 << 20
LOGD_LIMIT = 4 << 20
HELPER_LOG_LIMIT = 2 << 20
CHILD_LOG_LIMIT = 1 << 20
COMPLETED_CHILD_LOGS = 16


class BoundedLog:
    """A byte-limited rolling log; optionally expose a pipe to inherited stdout."""

    def __init__(self, path, limit, *, pipe=False):
        if limit < 2:
            raise ValueError("Log limit must be at least two bytes")
        self.name, self.limit, self.size = Path(path), limit, 0
        self.directory = os.open(self.name.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        self.log = self.writer = self.thread = self.wake = None
        try:
            self.log = self.open_file(self.name.name, os.O_CREAT | os.O_NONBLOCK)
            info = os.fstat(self.log)
            if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != os.getuid():
                raise ValueError("Log destination is not a private regular file")
            os.ftruncate(self.log, 0)
            if pipe:
                self.wake = os.eventfd(0, os.EFD_CLOEXEC)
                reader, self.writer = os.pipe()
                try:
                    self.thread = threading.Thread(target=self.drain, args=(reader,), daemon=True, name="AsgardLog")
                    self.thread.start()
                except BaseException:
                    self.thread = None
                    os.close(reader)
                    raise
        except BaseException:
            self.close()
            raise

    def open_file(self, name, flags):
        return os.open(name, os.O_RDWR | os.O_NOFOLLOW | flags, 0o600, dir_fd=self.directory)

    @staticmethod
    def write_all(fd, data):
        remaining = memoryview(data)
        while remaining:
            remaining = remaining[os.write(fd, remaining):]

    def append(self, data):
        if self.log is None:
            return  # a sink error must not stop draining a guest's pipe
        try:
            if self.size + len(data) <= self.limit:
                self.write_all(self.log, data)
                self.size += len(data)
                return
            # Reclaim in batches, keeping the last half plus this chunk where
            # possible. Replace atomically so a live reader sees a complete file.
            keep = max(0, min(self.size, self.limit // 2, self.limit - len(data)))
            tail = os.pread(self.log, keep, self.size - keep)
            new = ".rolling-" + uuid.uuid4().hex
            replacement = self.open_file(new, os.O_CREAT | os.O_EXCL)
            try:
                self.write_all(replacement, tail)
                self.write_all(replacement, memoryview(data)[-self.limit:])
                os.replace(new, self.name.name, src_dir_fd=self.directory, dst_dir_fd=self.directory)
                os.close(self.log)
                self.log, replacement = replacement, None
                self.size = len(tail) + min(self.limit, len(data))
            finally:
                if replacement is not None:
                    os.close(replacement)
                    os.unlink(new, dir_fd=self.directory)
        except OSError:
            os.close(self.log)
            self.log = None

    def drain(self, reader):
        try:
            poll = select.poll()
            poll.register(reader, select.POLLIN)
            poll.register(self.wake, select.POLLIN)
            while True:
                if any(fd == self.wake for fd, _ in poll.poll()):
                    return
                data = os.read(reader, 65536)
                if not data:
                    return
                self.append(data)
        finally:
            os.close(reader)

    def fileno(self):
        return self.writer

    def write(self, data):
        if self.writer is None:
            self.append(data)
        else:
            self.write_all(self.writer, data)

    def flush(self):
        pass  # no Python buffering

    def finish(self):
        if self.writer is not None:
            os.close(self.writer)
            self.writer = None
        if self.thread is not None:
            self.thread.join(timeout=1)
            if self.thread.is_alive():
                # A stray inherited descriptor cannot hang session teardown;
                # a quiet pipe otherwise needs no periodic wakeups.
                os.eventfd_write(self.wake, 1)
                self.thread.join()
            self.thread = None
        if self.wake is not None:
            os.close(self.wake)
            self.wake = None

    def close(self):
        self.finish()
        if self.log is not None:
            os.close(self.log)
            self.log = None
        if self.directory is not None:
            os.close(self.directory)
            self.directory = None

    def __enter__(self):
        return self

    def __exit__(self, *args):
        self.close()


def host_closed(log):
    # Android apps (Unity among them) may Process.killProcess themselves while
    # the launcher destroys the Activity after the user closed the window.
    # The marker is printed just before teardown, so the log tail suffices.
    try:
        with open(log.name, "rb") as stream:
            stream.seek(max(0, os.fstat(stream.fileno()).st_size - 65536))
            return b"\nAPP_HOST_CLOSED\n" in b"\n" + stream.read()
    except (AttributeError, OSError):
        return False


def publish(path, value):
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, delete=False) as stream:
        pending = Path(stream.name)
        try:
            json.dump(value, stream, sort_keys=True)
            stream.write("\n")
            stream.flush()
            os.fsync(stream.fileno())
            stream.close()
            pending.replace(path)
        finally:
            pending.unlink(missing_ok=True)


# System packages provisioned into every app root: WebView (ManagedLauncher)
# and microG (Tools/Android/android_microg.py UIDS).
RESERVED_APP_IDS = frozenset({10001, 19998, 19999})


def read_app_ids(path):
    ids = json.loads(path.read_text()) if path.exists() else {}
    if not isinstance(ids, dict) or any(type(v) is not int or not 10000 <= v <= 19999
                                        or v in RESERVED_APP_IDS for v in ids.values()) \
            or len(set(ids.values())) != len(ids):
        raise ValueError("Invalid app ID registry")
    return ids


def release_app_id(state, package):
    """Free a removed package's ID; a reinstall may receive another one."""
    if not (state / ".app-ids.json").exists(): return
    with (state / ".app-ids.lock").open("a+b") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        path = state / ".app-ids.json"
        ids = read_app_ids(path)
        if ids.pop(package, None) is not None: publish(path, ids)


def app_id(state, package):
    """Persist package identity independently of code updates and process IDs."""
    tools = str(Path(__file__).resolve().parents[2] / "Tools/Android")
    if tools not in sys.path: sys.path.insert(0, tools)
    import android_microg
    if package in android_microg.UIDS: return android_microg.UIDS[package]  # provisioned system apps
    state.mkdir(parents=True, exist_ok=True)
    with (state / ".app-ids.lock").open("a+b") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        path = state / ".app-ids.json"
        ids = read_app_ids(path)
        if package not in ids:
            available = next((v for v in range(10000, 20000)
                              if v not in RESERVED_APP_IDS and v not in ids.values()), None)
            if available is None: raise ValueError("Android app ID range exhausted")
            ids[package] = available
            publish(path, ids)
        return ids[package]


def session_log(session):
    """Prefer guest output once present; show preparation output before that."""
    guest = session.get("log")
    preparation = session.get("preparation_log") or (str(Path(guest).with_name("launcher.log")) if guest else None)
    existing = []
    for path in (guest, preparation):
        if not path: continue
        try:
            if Path(path).is_file():
                existing.append(path)
                if Path(path).stat().st_size: return path
        except OSError: continue
    return existing[0] if existing else None


ACTIVE = ("preparing", "running", "stopping")


def control(app, operation="status", **fields):
    path = app / "managed/session.json"
    if not path.is_file(): return {"state": "stopped"}
    saved = json.loads(path.read_text())
    if saved.get("state") not in ACTIVE: return saved
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(1)
            client.connect(saved["socket"])
            client.sendall(json.dumps(dict(fields, operation=operation, token=saved["token"])).encode() + b"\n")
            data = client.makefile("rb").readline(65537)
            if len(data) > 65536: raise ValueError("Oversized session reply")
            reply = json.loads(data)
            if reply.get("session_id") != saved["session_id"]: raise ValueError("Session identity changed")
            return reply
    except (OSError, KeyError, ValueError):
        # Never signal a PID from a stale file: it may now belong to another app.
        return dict(saved, state="interrupted", socket=None, token=None)


def wait_ended(app, session, timeout=15):
    """Follow a session until it has ended (or another has taken its place); its last known state after `timeout` seconds."""
    deadline = time.monotonic() + timeout
    while session.get("state") in ACTIVE and time.monotonic() < deadline:
        time.sleep(0.05)
        now = control(app)
        if now.get("session_id") != session.get("session_id"): return dict(session, state="stopped")
        session = now
    return session


def update_session_blocker(state):
    """Check the supervisors and their package locks, including hidden system apps and unfinished installs."""
    idle = ("stopped", "exited", "closed", "failed", "timed_out")
    active = ("preparing", "starting", "running", "stopping")
    problem = "Couldn't confirm which Android apps are running. Close them and try again."
    try:
        packages = list(Path(state).iterdir())
    except FileNotFoundError:
        return None
    except OSError:
        return problem
    try:
        for app in packages:
            if app.name.startswith("."):
                continue
            try:
                path = app / "managed/session.json"
                if not stat.S_ISREG(path.lstat().st_mode):
                    return problem
                with path.open("rb") as stream:
                    record = stream.read(65537)
                if len(record) > 65536:
                    return problem
                saved = json.loads(record)
            except (FileNotFoundError, NotADirectoryError):
                saved = {"state": "stopped"}
            if not isinstance(saved, dict):
                return problem
            phase = saved.get("state")
            if phase in active:
                supervisor, worker = saved.get("supervisor_pid"), saved.get("pid")
                if type(supervisor) is not int or supervisor <= 0 or (
                        worker is not None and (type(worker) is not int or worker <= 0)):
                    return problem
                if worker is None and phase in ("running", "stopping"):
                    return problem
                # A hard-killed supervisor may leave an old active record. Allow it only if both recorded
                # processes are gone. Do not send any signal or treat a broken status socket as idle.
                Path("/proc/self").stat()
                for pid in (supervisor, worker):
                    if pid is None:
                        continue
                    try:
                        Path(f"/proc/{pid}").stat()
                    except FileNotFoundError:
                        continue
                    return "Close running Android apps, including any Google sign-in or settings window, before updating."
            elif phase not in idle:
                return problem
            # Session.run marks the activity finished before its supervisor releases the package lock
            # (Google/trace cleanup and profile optimization). The same lock covers installing APKs too.
            # Probe an existing lock without creating it; this is a snapshot, not a global updater lock.
            try:
                fd = os.open(app / ".install.lock", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
            except (FileNotFoundError, NotADirectoryError):
                continue
            try:
                if not stat.S_ISREG(os.fstat(fd).st_mode):
                    return problem
                fcntl.flock(fd, fcntl.LOCK_SH | fcntl.LOCK_NB)
            except BlockingIOError:
                return "Wait for Android app installation or cleanup to finish before updating."
            finally:
                os.close(fd)
    except (OSError, ValueError):
        return problem
    return None


SESSION_RETENTION = 7 * 24 * 60 * 60
SESSION_ID = re.compile(r"[a-f0-9]{32}")
FINISHED_SESSION = ("closed", "exited", "failed", "stopped", "timed_out")
SESSION_FILES = {"session.json", "stdout.log", "logd.log", "launcher.log", "previous-stdout.log", "previous-logd.log"}
DIR_NOFOLLOW = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW


def prune_session_logs(app, *, now=None):
    """Prune only completed session history while the caller holds the app lock."""
    if not shutil.rmtree.avoids_symlink_attacks:
        return
    now = time.time() if now is None else now
    # Anchor every directory component below the library to an fd; a redirect
    # anywhere in the app or managed/session path cannot select another tree.
    from contextlib import ExitStack
    try:
        with ExitStack() as opened:
            def directory(name, parent=None):
                fd = os.open(name, DIR_NOFOLLOW, dir_fd=parent)
                opened.callback(os.close, fd)
                return fd

            managed = directory("managed", directory(app))
            sessions = directory("sessions", managed)
            protected = set()
            for pointer, log in (("last-run.log", "stdout.log"), ("last-logd.log", "logd.log")):
                try:
                    kind = os.stat(pointer, dir_fd=managed, follow_symlinks=False).st_mode
                except FileNotFoundError:
                    continue
                if stat.S_ISREG(kind):  # legacy, unversioned logs are outside retention
                    continue
                if not stat.S_ISLNK(kind):
                    return
                target = Path(os.readlink(pointer, dir_fd=managed))
                if (len(target.parts) != 3 or target.parts[0] != "sessions"
                    or not SESSION_ID.fullmatch(target.parts[1]) or target.parts[2] != log):
                    return  # cannot safely determine which record a nonstandard pointer protects
                protected.add(target.parts[1])
            current = read_session_metadata(managed)
            id_ = current.get("session_id") if isinstance(current, dict) else None
            if not isinstance(id_, str) or not SESSION_ID.fullmatch(id_):
                return
            protected.add(id_)

            complete = []
            for name in os.listdir(sessions):
                if not SESSION_ID.fullmatch(name):
                    continue
                try:
                    folder = os.open(name, DIR_NOFOLLOW, dir_fd=sessions)
                    try:
                        record = read_session_metadata(folder)
                    finally:
                        os.close(folder)
                except OSError:
                    continue
                if not isinstance(record, dict) or record.get("session_id") != name or record.get("package") != app.name:
                    continue
                status, ended, started = (record.get(key) for key in ("state", "ended_at", "started_at"))
                if status not in FINISHED_SESSION or not all(
                    type(value) in (int, float) and 0 < value <= now for value in (started, ended)
                ) or started > ended:
                    continue
                complete.append((ended, name, status))
            complete.sort(reverse=True)
            protected.update(item[1] for item in complete[:3])
            failed = next((name for _, name, status in complete if status in ("failed", "timed_out")), None)
            if failed:
                protected.add(failed)

            for ended, name, _ in complete:
                if ended > now - SESSION_RETENTION or name in protected:
                    continue
                try:
                    folder = os.open(name, DIR_NOFOLLOW, dir_fd=sessions)
                    try:
                        if not session_logs_only(folder):
                            continue
                    finally:
                        os.close(folder)
                    shutil.rmtree(name, dir_fd=sessions)
                except OSError:
                    continue
    except OSError:
        return  # missing/no longer installed, or a nonstandard/unreadable tree


def read_session_metadata(directory):
    try:
        fd = os.open("session.json", os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK, dir_fd=directory)
        with os.fdopen(fd, "rb") as stream:
            info = os.fstat(stream.fileno())
            if stat.S_ISREG(info.st_mode) and info.st_size <= 65536:
                encoded = stream.read(65537)
                if len(encoded) <= 65536:
                    return json.loads(encoded)
    except (OSError, ValueError, RecursionError):
        return None


def session_logs_only(directory):
    """Leave unrecognized artifacts and redirected paths in place."""
    for entry in os.listdir(directory):
        mode = os.stat(entry, dir_fd=directory, follow_symlinks=False).st_mode
        if (entry in SESSION_FILES or re.fullmatch(r"\.rolling-[a-f0-9]{32}", entry)) and stat.S_ISREG(mode):
            continue
        if entry != "processes" or not stat.S_ISDIR(mode):
            return False
        child = os.open(entry, DIR_NOFOLLOW, dir_fd=directory)
        try:
            for log in os.listdir(child):
                if log not in ("broker.log", "zygote.log") and not re.fullmatch(
                    r"(?:[a-f0-9]{32}\.log|\.rolling-[a-f0-9]{32})", log
                ):
                    return False
                if not stat.S_ISREG(os.stat(log, dir_fd=child, follow_symlinks=False).st_mode):
                    return False
        finally:
            os.close(child)
    return True


class LaunchStopped(Exception):
    """The app was stopped while its launch was still being prepared."""


class Session:
    def __init__(self, app, package, uid, session_id=None):
        self.app = app
        self.task_control = None
        self.link_control = None  # gives the app a link from the desktop (android_links)
        self.id = session_id or uuid.uuid4().hex
        if not SESSION_ID.fullmatch(self.id):
            raise ValueError("Invalid session ID")
        self.directory = app / "managed/sessions" / self.id
        self.directory.mkdir(parents=True, exist_ok=True)
        self.path = app / "managed/session.json"
        self.stop = threading.Event()
        self.closed = threading.Event()
        self.lock = threading.RLock()
        self.started = time.monotonic()
        self.played, self.in_front_since = 0.0, None    # seconds the app was in front, and since when it is now
        self.data = {"session_id": self.id, "package": package, "uid": uid,
                     "state": "preparing", "phase": "Preparing app", "supervisor_pid": os.getpid(), "pid": None,
                     "started_at": time.time(), "exit_code": None,
                     "log": str(self.directory.resolve() / "stdout.log"),
                     "preparation_log": str(self.directory.resolve() / "launcher.log"),
                     "logd": str(self.directory.resolve() / "logd.log"),
                     "token": uuid.uuid4().hex}

    def snapshot(self):
        with self.lock:
            now = 0 if self.in_front_since is None else time.monotonic() - self.in_front_since     # since the last update
            return dict(self.data, played_seconds=round(self.played + now, 1), played_at=time.time(), elapsed_seconds=round(time.monotonic() - self.started, 2),
                        stop_requested=self.stop.is_set())

    def check(self):
        """Called throughout a launch's preparation, wherever giving up leaves the app as it was."""
        if self.stop.is_set(): raise LaunchStopped()

    def begin(self, phase, **changes):
        """Start the next step of the preparation, unless the app was stopped meanwhile."""
        self.check()
        self.update(phase=phase, **changes)

    def update(self, **changes):
        with self.lock:
            # The preparation log records how long each launch phase took, for startup-time work.
            phase = changes.get("phase")
            if phase is not None and phase != self.data.get("phase"):
                now = time.monotonic()
                mark = getattr(self, "phase_started", self.started)
                print(f"{self.data.get('phase')}: {now - mark:.2f} s", flush=True)
                self.phase_started = now
            self.data.update(changes)
            now = time.monotonic()
            if self.in_front_since is not None: self.played += now - self.in_front_since
            self.in_front_since = now if self.data["state"] == "running" and not self.data.get("background") else None
            self.data["played_seconds"] = round(self.played, 1)
            publish(self.path, self.data)
            publish(self.directory / "session.json", self.data)

    def _serve(self):
        while not self.closed.is_set():
            since = self.in_front_since
            if since is not None and time.monotonic() - since >= 60: self.update()     # a power cut loses a minute at most
            try: client, _ = self.server.accept()
            except socket.timeout: continue
            except OSError: return
            with client:
                try:
                    client.settimeout(1)
                    _, uid, _ = struct.unpack("3i", client.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                    if uid != os.getuid(): continue
                    request = json.loads(client.makefile("rb").readline(16385))  # an open_link carries a link
                    if not hmac.compare_digest(str(request.get("token", "")), self.data["token"]): continue
                    if request.get("operation") == "stop": self.stop.set()
                    elif request.get("operation") == "resume":
                        if self.task_control is None:
                            client.sendall(json.dumps(dict(self.snapshot(), error="Task resume is unavailable")).encode() + b"\n")
                            continue
                        self.task_control(True)
                    elif request.get("operation") == "open_link":
                        from android_links import checked
                        try:
                            checked(request.get("url"))
                            if self.link_control is None: raise ValueError("The app cannot take a link yet")
                            self.link_control(request["url"])
                        except ValueError as refused:
                            client.sendall(json.dumps(dict(self.snapshot(), error=str(refused))).encode() + b"\n")
                            continue
                    elif request.get("operation") != "status": continue
                    client.sendall(json.dumps(self.snapshot()).encode() + b"\n")
                except (OSError, ValueError): continue

    def __enter__(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-session-", dir="/tmp")
        self.server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.server.settimeout(0.2)
        self.data["socket"] = str(Path(self.temporary.name) / "control")
        self.server.bind(self.data["socket"])
        self.server.listen(8)
        self.update()
        self.thread = threading.Thread(target=self._serve, name="app-control", daemon=True)
        self.thread.start()
        return self

    def logs(self):
        # Preserve the previous unversioned logs when upgrading old app state.
        for old, name in (("last-run.log", "stdout.log"), ("last-logd.log", "logd.log")):
            target = self.directory / name
            target.touch(exist_ok=False)
            latest = self.app / "managed" / old
            if latest.exists() and not latest.is_symlink():
                latest.rename(self.directory / ("previous-" + name))
            pending = latest.with_name("." + old + "-" + self.id)
            pending.symlink_to(target.relative_to(latest.parent))
            pending.replace(latest)
        return self.directory / "stdout.log", self.directory / "logd.log"

    def run(self, command, *, stdout, env=None, timeout=0):
        child = None
        old_term = signal.getsignal(signal.SIGTERM)
        def interrupted(signum, frame): raise KeyboardInterrupt
        signal.signal(signal.SIGTERM, interrupted)
        code, reason = 1, "failed"
        try:
            if self.stop.is_set():
                code, reason = 143, "stopped"
            else:
                become_subreaper()
                child = subprocess.Popen(command, stdout=stdout, stderr=subprocess.STDOUT,
                                         env=env, start_new_session=True)
                self.update(state="running", phase="App process running", pid=child.pid)
                deadline = time.monotonic() + timeout if timeout else None
                while True:
                    result = process_result(child.pid)
                    if result is not None:
                        code = result
                        reason = "exited" if code == 0 else "failed"
                        break
                    if self.stop.wait(0.05):
                        code, reason = 143, "stopped"
                        break
                    if deadline is not None and time.monotonic() >= deadline:
                        code, reason = 124, "timed_out"
                        break
        except KeyboardInterrupt:
            code, reason = 130, "stopped"
        finally:
            signal.signal(signal.SIGTERM, old_term)
            if child is not None:
                self.update(state="stopping")
                terminate_group(child, command[0])
            if isinstance(stdout, BoundedLog):
                stdout.finish()  # drain final output before looking for the close marker
            if reason == "failed" and code == 128 + signal.SIGKILL and host_closed(stdout):
                reason = "closed"
            self.update(state=reason, exit_code=code, ended_at=time.time())
        # A user closing the window is a normal ending: the app's own SIGKILL stays in the record, not in the status.
        return 0 if reason == "closed" else code

    def __exit__(self, kind, error, traceback):
        if isinstance(error, LaunchStopped):
            self.update(state="stopped", exit_code=143, ended_at=time.time())
        elif error is not None or self.data["state"] == "preparing":
            self.update(state="failed", exit_code=1, error=str(error) if error else "App did not start",
                        ended_at=time.time())
        import android_playtime
        android_playtime.collect(self.app)
        self.closed.set()
        self.server.close()
        self.thread.join(timeout=1.5)
        self.temporary.cleanup()
