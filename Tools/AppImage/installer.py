"""The installer the AppImage runs: puts bifrost-emu and, if chosen, Asgard (Android apps) under a prefix, ~/.local by
default, or updates what is already there. Asgard needs the LineageOS image: it is downloaded and unpacked in a staging
copy of the Asgard tree under ~/.cache/bifrost, and then installed by Scripts/Setup/install-asgard.py like a checkout's.

The AppImage carries everything it runs: its own Python with PySide6 for this window and the app library, a Java runtime
for apksigner, debugfs and readelf for the image. They go to <prefix>/share/bifrost/runtime, where the `asgard` command
and Scripts/Android/android_paths.py look for them.

An install this AppImage made is recorded in <prefix>/share/bifrost/appimage-install.json (commit, commit date, runtime
stamp; BUILD.json in the AppImage holds its own). An update starts the staging tree from the installed Android framework,
ART and microG, so the image is downloaded again only when the scripts pin another one; the runtime is copied again only
when its stamp changed.

  installer.py               opens the window (the terminal mode without a display)
  installer.py --cli [--yes] [--prefix DIR] [--no-asgard]
  installer.py --uninstall [--prefix DIR]   removes what the installer put there; installed apps and saves are kept
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

APPDIR = Path(os.environ.get("APPDIR") or Path(__file__).resolve().parent)
PAYLOAD = APPDIR / "payload"
RUNTIME = APPDIR / "runtime"


def load_json(path, default):
    try:
        return json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return default


BUILD = load_json(APPDIR / "BUILD.json", {})
VERSION = BUILD.get("version") or "unknown"
ENTRY = "bifrost-asgard.desktop"
RECORD = "share/bifrost/appimage-install.json"
ASGARD_MARKER = "share/bifrost/asgard/.asgard-install"
LICENSES = "share/bifrost/licenses"      # of everything this AppImage carries; the library's About page opens it
# Trees an update carries from the installed Asgard into the staging tree (the provisioning steps keep what is current).
REUSED = ("build/android-framework/rootfs", "build/android-art/rootfs", "build/microg")


class Cancelled(Exception):
    """The user stopped the install. Whatever was downloaded stays, so running the installer again continues."""


def cache_home():
    xdg = os.environ.get("XDG_CACHE_HOME", "")
    return Path(xdg) if xdg.startswith("/") else Path.home() / ".cache"


def data_home():
    xdg = os.environ.get("XDG_DATA_HOME", "")
    return Path(xdg) if xdg.startswith("/") else Path.home() / ".local/share"


def stage_dir():
    return cache_home() / "bifrost/appimage-stage"


def file_sha256(path):
    try:
        with open(path, "rb") as stream:
            return hashlib.file_digest(stream, "sha256").hexdigest()
    except OSError:
        return None


def label(version, revision):
    return f"{version} ({revision})" if revision else version


def duration(seconds):
    minutes, seconds = divmod(int(seconds), 60)
    hours, minutes = divmod(minutes, 60)
    return f"{hours}:{minutes:02d}:{seconds:02d}" if hours else f"{minutes}:{seconds:02d}"


def survey(prefix):
    """What is installed in `prefix` and how this AppImage compares: state is new, current, outdated, newer (the install
    is newer than this AppImage) or source (made from a checkout or a package; it cannot be dated without git)."""
    prefix = Path(prefix).expanduser()
    record = load_json(prefix / RECORD, None)
    asgard = (prefix / ASGARD_MARKER).is_file()
    mine = label(VERSION, BUILD.get("revision"))
    # Built from source since this installer ran (`make bootstrap`, `make install` or install-asgard.py from a checkout):
    # the emulator is not the one it installed, or the Asgard marker names a checkout's revision (installs from this
    # AppImage's staging tree, which has no git, name none).
    source_revision = load_json(prefix / ASGARD_MARKER, {}).get("source_revision")
    if record and (source_revision or (record.get("emulator") and
                                       file_sha256(prefix / "bin/bifrost-emu") != record.get("emulator"))):
        record = None
    if record:
        theirs = label(record.get("version", "?"), record.get("revision"))
        asgard = asgard or bool(record.get("asgard"))
        if record.get("revision") and record.get("revision") == BUILD.get("revision"):
            return dict(installed=record.get("version", "?"), state="current", asgard=asgard,
                        summary=f"bifrost-emu {theirs} is installed here and up to date.")
        if record.get("committed", 0) > BUILD.get("committed", 0):
            return dict(installed=record.get("version", "?"), state="newer", asgard=asgard,
                        summary=f"bifrost-emu {theirs} is installed here, which is newer than this AppImage ({mine}).")
        return dict(installed=record.get("version", "?"), state="outdated", asgard=asgard,
                    summary=f"bifrost-emu {theirs} is installed here and out of date: this AppImage has {mine}.")
    if asgard or (prefix / "bin/bifrost-emu").is_file():
        what = f"made from source ({source_revision})" if source_revision else "made from source or another installer"
        return dict(state="source", asgard=asgard,
                    summary=f"An install {what} is here. Update replaces it with this AppImage's {mine}.")
    return dict(state="new", asgard=True, summary=f"Nothing is installed here yet. This installs bifrost-emu {mine}.")


def space_estimate(prefix, asgard):
    """Conservative first-install budgets, in decimal GB. Updates can reuse cached files.
    Combine the budgets only if the destination and staging area share a filesystem.
    """
    # The bundled runtime takes about 0.5 GB, installed Asgard another 1.4 GB.
    # Setup also keeps a 1.1 GB archive, a 2.4 GB raw image and a staged Android tree.
    locations = [(Path(prefix).expanduser(), 2 if asgard else 0.6)]
    if asgard:
        locations.append((stage_dir(), 5))
    volumes = {}
    for path, needed in locations:
        parent = path.resolve()
        while not parent.exists() and parent != parent.parent:
            parent = parent.parent
        device = parent.stat().st_dev
        if device in volumes:
            volumes[device][2] += needed
        else:
            volumes[device] = [path, parent, needed]
    lines, low = [], False
    for path, parent, needed in volumes.values():
        free = shutil.disk_usage(parent).free / 1e9
        low = low or free < needed
        where = f" in {path}" if len(volumes) > 1 else ""
        lines.append(f"Allow {needed:g} GB for setup{where} · {free:.1f} GB available")
    return "\n".join(lines), low


def other_installs(prefix):
    """Other installs of bifrost-emu a shell may find, with a note when one comes first on PATH."""
    prefix = Path(prefix).expanduser().resolve()
    path = [Path(entry).resolve() for entry in os.environ.get("PATH", "").split(os.pathsep) if entry]
    ours = prefix / "bin"
    notes = []
    for other in (Path("/usr/local"), Path("/usr"), Path.home() / ".local"):
        binary = other / "bin/bifrost-emu"
        if other.resolve() == prefix or not binary.is_file():
            continue
        before = ours in path and other / "bin" in path and path.index(other / "bin") < path.index(ours)
        notes.append(f"Another bifrost-emu is installed in {other}"
                     + (f"; it comes first on PATH, so it is the one `bifrost-emu` and `asgard` run." if before else
                        f"; this install in {prefix} comes first on PATH." if ours in path else "."))
    return notes


def replace_tree(source, destination):
    """Copy `source` over `destination` as a whole: the old tree is moved aside first and removed after, so an
    interrupted copy never leaves a mix of two versions."""
    destination.parent.mkdir(parents=True, exist_ok=True)
    fresh = Path(tempfile.mkdtemp(prefix=f".{destination.name}.new-", dir=destination.parent))
    try:
        shutil.copytree(source, fresh, symlinks=True, dirs_exist_ok=True)
        old = None
        if destination.exists() or destination.is_symlink():
            old = destination.with_name(f".{destination.name}.old-{os.getpid()}")
            destination.rename(old)
        fresh.rename(destination)
        if old is not None:
            shutil.rmtree(old, ignore_errors=True)
    except BaseException:
        shutil.rmtree(fresh, ignore_errors=True)
        raise


def replace_file(source, destination, mode=None):
    destination.parent.mkdir(parents=True, exist_ok=True)
    temporary = destination.with_name(f".{destination.name}.new-{os.getpid()}")
    shutil.copy2(source, temporary, follow_symlinks=True)
    if mode is not None:
        temporary.chmod(mode)
    os.replace(temporary, destination)


class StepList:
    """The steps the window lists: the finished ones, each once, and the current one."""

    def __init__(self):
        self.clear()

    def clear(self):
        self.finished, self.current = [], ""

    def begin(self, title):
        if self.current and self.current not in self.finished:
            self.finished.append(self.current)
        if title in self.finished:  # it goes on: Asgard's update continues after the Android files it needed
            self.finished.remove(title)
        self.current = title

    def text(self, failed=False):
        return "\n".join([f"✓  {title}" for title in self.finished] + ([f"✕  {self.current}"] if failed and self.current else []))


class Installer:
    """The window and terminal share these steps. Report a phase title, complete log lines and live download status."""

    def __init__(self, prefix, asgard, log=print, status=None, phase=None):
        self.prefix, self.asgard = Path(prefix).expanduser().resolve(), asgard
        self.log, self.status = log, status or (lambda text: None)
        self.phase = phase or (lambda title: None)
        self.stopping, self.process, self.lock = threading.Event(), None, threading.Lock()

    @property
    def runtime(self):
        return self.prefix / "share/bifrost/runtime"

    def environment(self):
        """What the provisioning scripts find on PATH: the bundled tools, Java and Python first."""
        tools = [RUNTIME / "tools/bin", RUNTIME / "java/bin", RUNTIME / "python/bin"]
        # GIT_DIR: install-asgard.py records the checkout's git revision, and git would find any repository above the
        # staging tree (a home kept in git); an install from here has none.
        # BIFROST_MEDIA_CACHE: the Android image is kept in the user's cache, not in the staging tree that is deleted
        # after an install, so an install that needs it again resumes instead of downloading 1.09 GB once more.
        # PYTHONUNBUFFERED: a step's lines reach the log as it prints them, not in one block when it ends.
        # BIFROST_PROGRESS: the downloads write their in-place line through the pipe, so the window can show it live.
        return dict(os.environ, PATH=os.pathsep.join([*map(str, tools), os.environ.get("PATH", "")]),
                    PYTHONNOUSERSITE="1", PYTHONUNBUFFERED="1", GIT_DIR=os.devnull, BIFROST_PROGRESS="inline",
                    BIFROST_MEDIA_CACHE=str(cache_home() / "bifrost/android-media"))

    def cancel(self):
        """Stop at the next check: the step that is running is killed and nothing after it starts. The next run picks
        up where this one left off, since downloads resume and the staging tree is kept."""
        self.stopping.set()
        self.log("Stopping.")
        with self.lock:
            process = self.process
        if process is not None and process.poll() is None:
            try:
                os.killpg(process.pid, signal.SIGTERM)  # the step and whatever it started (cp, debugfs, python)
            except OSError:
                pass

    def check_stopped(self):
        if self.stopping.is_set():
            raise Cancelled("stopped")

    @staticmethod
    def _terminate(process):
        """Stop a step's whole process group and reap it. Bounded: a step that will not go gets SIGKILL."""
        for number, sig in enumerate((signal.SIGTERM, signal.SIGKILL)):
            if process.poll() is not None:
                return
            try:
                os.killpg(process.pid, sig)
            except OSError:
                return
            try:
                process.wait(timeout=5)
                return
            except subprocess.TimeoutExpired:
                if number:
                    return

    def step(self, title):
        """Start a phase: what happens from here on, in plain words. Name only work that is done: an update that keeps its
        Android files lists no Android step. The setup scripts name their own ("== " lines, download_progress.announce)."""
        self.phase(title)
        self.status("")
        self.log("")
        self.log(title)

    def run(self, *command, cwd, title=None):
        """Run one step, passing its output on: \\r-ended updates go to status(), finished lines to log()."""
        self.check_stopped()
        if title:
            self.step(title)
        self.log("  $ " + " ".join(str(part) for part in command))
        # A process group of its own, so cancel() takes the whole step down, not just the script it started.
        process = subprocess.Popen([str(part) for part in command], cwd=cwd, env=self.environment(),
                                   stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True)
        with self.lock:
            self.process = process
        try:
            pending = b""
            while chunk := process.stdout.read1(4096):
                pending += chunk
                while True:
                    cut = min((i for i in (pending.find(b"\n"), pending.find(b"\r")) if i >= 0), default=-1)
                    if cut < 0:
                        break
                    line, ending, pending = (pending[:cut].decode(errors="replace"), pending[cut:cut + 1],
                                             pending[cut + 1:])
                    if ending == b"\r":
                        self.status(line.strip())
                    elif line.startswith("== "):
                        self.step(line[3:])
                    elif line.strip():
                        self.log(line)
            if pending.strip():
                self.log(pending.decode(errors="replace"))
            status = process.wait()
        except BaseException:
            # Ctrl-C in a terminal: the step has a session of its own, so it would otherwise outlive this process.
            self._terminate(process)
            raise
        finally:
            process.stdout.close()
            with self.lock:
                self.process = None
        self.check_stopped()  # killed by cancel(): that is not a failure of the step
        if status != 0:
            raise RuntimeError(f"{Path(str(command[1] if len(command) > 1 else command[0])).name} failed "
                               f"(exit status {process.returncode}); see the lines above")

    def check_prefix(self):
        self.prefix.mkdir(parents=True, exist_ok=True)
        if not os.access(self.prefix, os.W_OK):
            raise RuntimeError(f"{self.prefix} is not writable. Choose a folder in your home, such as ~/.local.")

    def install_emulator(self):
        self.log(f"Installing bifrost-emu {VERSION} in {self.prefix / 'bin'}")
        replace_file(PAYLOAD / "bin/bifrost-emu", self.prefix / "bin/bifrost-emu", 0o755)
        replace_file(PAYLOAD / "bin/bifrost-app", self.prefix / "bin/bifrost-app", 0o755)
        for library in sorted((PAYLOAD / "lib/bifrost").iterdir()):
            replace_file(library, self.prefix / "lib/bifrost" / library.name)
        setup = PAYLOAD / "linux-setup"
        target = self.prefix / "share/bifrost/setup"
        for file in sorted(p for p in setup.rglob("*") if p.is_file()):
            replace_file(file, target / file.relative_to(setup))
        replace_tree(APPDIR / "licenses", self.prefix / LICENSES)

    def install_runtime(self):
        record = load_json(self.prefix / RECORD, {})
        complete = all((self.runtime / part).is_dir() for part in ("python", "java", "tools"))
        if complete and BUILD.get("runtime") and record.get("runtime") == BUILD.get("runtime"):
            self.log("The bundled Python, Java and tools are unchanged")
            return
        self.step("Copying Python, Java and the setup tools")
        self.log(f"Installing them in {self.runtime}")
        for part in ("python", "java", "tools"):
            replace_tree(RUNTIME / part, self.runtime / part)

    def install_asgard(self):
        stage, installed = stage_dir(), self.prefix / "share/bifrost/asgard"
        update = (installed / ".asgard-install").is_file()
        name = "Asgard (Android app library)"
        self.step(f"Updating {name}" if update else "Copying Asgard's setup files")
        self.log(f"Staging files in {stage}")
        stage.mkdir(parents=True, exist_ok=True)
        # The scripts, tools and prebuilt parts come from this AppImage every time; what the steps below download or
        # build (the framework and ART trees, microG) stays, so a rerun resumes. The Android image itself is kept in
        # ~/.cache/bifrost (see environment()), so it survives this tree being removed at the end.
        for part in sorted(path for path in (PAYLOAD / "asgard").iterdir()):
            self.check_stopped()
            target = stage / part.name
            if part.name == "build":
                for built in part.iterdir():
                    replace_tree(built, target / built.name)
            elif part.is_dir():
                replace_tree(part, target)
            else:
                replace_file(part, target)
        replace_file(PAYLOAD / "bin/bifrost-emu", stage / "bifrost-emu", 0o755)  # the emulator this Asgard pairs with
        # An update starts from what is installed: the framework step keeps a tree its scripts still accept, so the image
        # is downloaded again only when they pin another one.
        if update:
            for part in REUSED:
                if (installed / part).is_dir() and not (stage / part).exists():
                    self.log(f"Starting from the installed {part}")
                    (stage / part).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copytree(installed / part, stage / part, symlinks=True)
        python = RUNTIME / "python/bin/python3"
        self.run(python, "Tools/Android/android_framework.py", "--replace-obsolete", cwd=stage)
        if not (stage / "build/android-art/rootfs/bifrost-art.json").is_file():
            self.run(python, "Tools/Android/android_art.py", "--replace-obsolete", cwd=stage)
        self.run(python, "Tools/Android/android_microg.py", cwd=stage)
        self.run(python, "Scripts/Setup/install-asgard.py", "--prefix", self.prefix, "--no-build", cwd=stage,
                 title=f"Updating {name}" if update else f"Installing {name}")
        self.check_stopped()
        self.write_entry()
        self.log(f"Removing the staging copy in {stage}")
        shutil.rmtree(stage, ignore_errors=True)

    def write_entry(self):
        icon = self.prefix / "share/icons/hicolor/scalable/apps/bifrost-emu.svg"
        replace_file(APPDIR / "bifrost-emu-icon.svg", icon)
        entry = data_home() / "applications" / ENTRY
        entry.parent.mkdir(parents=True, exist_ok=True)
        entry.write_text("[Desktop Entry]\nType=Application\nName=Bifrost Android apps\n"
                         "Comment=Install and play Android apps with bifrost-emu\n"
                         f"Exec={self.prefix / 'bin/asgard'} launcher\nIcon={icon}\nTerminal=false\n"
                         "Categories=Game;Emulator;\n")
        self.log(f"Added '{entry.stem}' to the application menu")

    def write_record(self):
        record = self.prefix / RECORD
        record.parent.mkdir(parents=True, exist_ok=True)
        temporary = record.with_name(record.name + ".new")
        temporary.write_text(json.dumps({**BUILD, "asgard": self.asgard or (self.prefix / ASGARD_MARKER).is_file(),
                                         "emulator": file_sha256(self.prefix / "bin/bifrost-emu"),
                                         "updated_at": int(time.time())}) + "\n")
        os.replace(temporary, record)

    def install(self):
        self.check_stopped()
        self.step("Updating Bifrost" if (self.prefix / "bin/bifrost-emu").is_file() else "Installing Bifrost")
        self.check_prefix()
        self.install_emulator()
        self.check_stopped()
        self.install_runtime()
        if self.asgard:
            self.install_asgard()
        self.check_stopped()
        self.write_record()
        for note in other_installs(self.prefix):
            self.log("Note: " + note)
        if str(self.prefix / "bin") not in os.environ.get("PATH", "").split(os.pathsep):
            self.log(f"Note: add {self.prefix / 'bin'} to PATH to run bifrost-emu and asgard by name.")
        self.log("Done.")

    def uninstall(self):
        self.step("Removing Bifrost")
        tree = self.prefix / "share/bifrost/asgard"
        if tree.exists():
            self.run(RUNTIME / "python/bin/python3", PAYLOAD / "asgard/Scripts/Setup/install-asgard.py",
                     "--prefix", self.prefix, "--uninstall", cwd=PAYLOAD / "asgard")
        for path in (self.prefix / "bin/bifrost-emu", self.prefix / "bin/bifrost-app",
                     data_home() / "applications" / ENTRY, self.prefix / RECORD,
                     self.prefix / "share/icons/hicolor/scalable/apps/bifrost-emu.svg"):
            path.unlink(missing_ok=True)
        for library in (PAYLOAD / "lib/bifrost").iterdir():
            (self.prefix / "lib/bifrost" / library.name).unlink(missing_ok=True)
        shutil.rmtree(self.runtime, ignore_errors=True)
        shutil.rmtree(self.prefix / LICENSES, ignore_errors=True)
        setup = PAYLOAD / "linux-setup"
        target = self.prefix / "share/bifrost/setup"
        for file in (p for p in setup.rglob("*") if p.is_file()):
            (target / file.relative_to(setup)).unlink(missing_ok=True)
        folders = sorted((p.relative_to(setup) for p in setup.rglob("*") if p.is_dir()),
                         key=lambda p: len(p.parts), reverse=True)
        for directory in [*(target / p for p in folders), target,
                          self.prefix / "lib/bifrost", self.prefix / "share/bifrost"]:
            try:
                directory.rmdir()
            except OSError:
                pass
        self.log("Removed. Installed Android apps and their saves are kept in "
                 f"{data_home() / 'bifrost/android'}; delete that folder to remove them too.")


# The question asked before going ahead, and whether --yes answers it with yes.
QUESTIONS = {"new": ("Install?", True), "outdated": ("Update it now?", True), "source": ("Update it now?", True),
             "current": ("Reinstall it anyway?", False), "newer": ("Install this older version anyway?", False)}


def terminal(args):
    found = survey(args.prefix)
    # A status line updates in place on a terminal; piped, the finished lines say enough on their own.
    terminal = sys.stdout.isatty()
    installer = Installer(args.prefix, not args.no_asgard,
                          log=(lambda text: print("\r\x1b[K" + text) if terminal else print(text)),
                          status=(lambda text: print("\r\x1b[K" + text, end="", flush=True)) if terminal else None)
    def stopping(call):
        """Run one of the two, and turn a stop into a line rather than a traceback (Ctrl-C reaches this process only:
        each step has a session of its own so cancel() can take it down)."""
        try:
            call()
        except (KeyboardInterrupt, Cancelled):
            installer.cancel()
            print("Stopped. Run the installer again to carry on: what was already downloaded is kept.", file=sys.stderr)
            return 1
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            print(f"error: {error}", file=sys.stderr)
            return 1
        return 0

    if args.uninstall:
        return stopping(installer.uninstall)
    print(found["summary"])
    for note in other_installs(args.prefix):
        print("Note: " + note)
    if installer.asgard:
        print("Asgard (Android apps) is included" + (": the first install downloads the LineageOS image, about 1.1 GB."
                                                     if found["state"] == "new" else "."))
    question, default = QUESTIONS[found["state"]]
    if args.yes:
        if not default:
            print("Nothing to do (run without --yes to choose).")
            return 0
    else:
        answer = input(f"{question} [{'Y/n' if default else 'y/N'}] ").strip().lower()
        if not (answer in ("y", "yes") or (default and answer == "")):
            return 1
    return stopping(installer.install)


def window(args):
    from PySide6.QtCore import Qt, QThread, QTimer, Signal
    from PySide6.QtGui import QFont, QIcon
    from PySide6.QtWidgets import (QApplication, QFileDialog, QHBoxLayout, QLabel, QLineEdit, QMessageBox,
                                   QPlainTextEdit, QProgressBar, QPushButton, QRadioButton, QVBoxLayout, QWidget)

    class Worker(QThread):
        line, progress, phase = Signal(str), Signal(str), Signal(str)

        def __init__(self, prefix, asgard, uninstall, updating):
            super().__init__()
            self.installer = Installer(prefix, asgard, self.line.emit, self.progress.emit, self.phase.emit)
            self.updating = updating
            self.removing, self.error, self.stopped = uninstall, "", False

        def run(self):
            try:
                self.installer.uninstall() if self.removing else self.installer.install()
            except Cancelled:
                self.stopped = True
            except Exception as error:
                self.error = str(error) or type(error).__name__

    class Choice(QRadioButton):
        def hitButton(self, point):
            return self.rect().contains(point)

    class Window(QWidget):
        worker = None
        prefix = None
        has_asgard = False

        def closeEvent(self, event):
            if self.worker is not None:
                event.ignore()  # Stop first. Never destroy a running installer thread.
            else:
                super().closeEvent(event)

    application = QApplication(sys.argv[:1])
    application.setApplicationName("Bifrost installer")
    icon = QIcon(str(APPDIR / "bifrost-emu-icon.svg"))
    application.setWindowIcon(icon)
    root = Window()
    root.setWindowTitle(f"Bifrost {VERSION} installer")
    dark = root.palette().window().color().lightness() < 128
    accent, tint, muted, edge = (("#8de2cf", "#203d39", "#bdc9c8", "#586463") if dark else
                                 ("#21665e", "#e4f3ed", "#536360", "#bfcac6"))
    root.setStyleSheet(f"""
        QLabel#muted {{ color: {muted}; }}
        QPushButton, QLineEdit {{ min-height: 1.6em; padding: 4px 12px; }}
        QLineEdit, QRadioButton, QPushButton {{ background: palette(base); border: 1px solid {edge}; border-radius: 7px; }}
        QRadioButton {{ padding: 13px; spacing: 10px; font-weight: bold; }}
        QPushButton:hover, QRadioButton:hover {{ border-color: {accent}; }}
        QRadioButton:checked {{ background: {tint}; color: {accent}; border-color: {accent}; }}
        QRadioButton:focus, QLineEdit:focus, QPushButton:focus {{ border: 2px solid {accent}; }}
        QPushButton#primary {{ background: #266c62; color: white; font-weight: bold;
                               border: 2px solid transparent; border-radius: 7px; padding: 5px 20px; }}
        QPushButton#primary:hover {{ background: #1b574f; }}
        QPushButton#primary:focus {{ border-color: #78cdbb; }}
        QPushButton#primary:disabled {{ background: {edge}; color: palette(window-text); }}
        QPushButton#link {{ color: {accent}; padding: 4px; background: transparent; border: none; }}
        QPushButton#link:hover, QPushButton#link:focus {{ text-decoration: underline; }}
        QProgressBar {{ border: none; background: {edge}; border-radius: 4px; }}
        QProgressBar::chunk {{ background: {accent}; border-radius: 4px; }}
    """)

    def text(value="", *, scale=1, bold=False, secondary=False):
        widget = QLabel(value)
        widget.setTextFormat(Qt.TextFormat.PlainText)
        widget.setWordWrap(True)
        font = widget.font()
        if font.pointSizeF() > 0:
            font.setPointSizeF(font.pointSizeF() * scale)
        font.setBold(bold)
        widget.setFont(font)
        if secondary:
            widget.setObjectName("muted")
        return widget

    layout = QVBoxLayout(root)
    layout.setContentsMargins(26, 24, 26, 20)
    layout.setSpacing(14)
    header = QHBoxLayout()
    header.setSpacing(16)
    logo = QLabel()
    logo.setPixmap(icon.pixmap(56, 56))
    header.addWidget(logo)
    titles = QVBoxLayout()
    titles.setSpacing(3)
    title = text("Install Bifrost", scale=1.65, bold=True)
    version = text(secondary=True)
    titles.addWidget(title)
    titles.addWidget(version)
    header.addLayout(titles, 1)
    layout.addLayout(header)

    setup = QWidget()
    options = QVBoxLayout(setup)
    options.setContentsMargins(0, 4, 0, 0)
    options.setSpacing(9)
    android = Choice("Android games and ARM64 Linux apps  ·  Bifrost + Asgard")
    emulator = Choice("ARM64 Linux apps only  ·  Bifrost")
    for choice in (android, emulator):
        options.addWidget(choice)
    description = text(secondary=True)
    options.addWidget(description)
    options.addSpacing(8)
    options.addWidget(text("Install folder", bold=True))
    row = QHBoxLayout()
    folder = QLineEdit(str(Path(args.prefix).expanduser()))
    folder.setAccessibleName("Install folder")
    browse = QPushButton("Choose…")
    row.addWidget(folder, 1)
    row.addWidget(browse)
    options.addLayout(row)
    space = text(secondary=True)
    options.addWidget(space)
    layout.addWidget(setup)

    steps, finished_steps = StepList(), text(secondary=True)
    stage = text(scale=1.12, bold=True)
    bar = QProgressBar()
    bar.setTextVisible(False)
    bar.setFixedHeight(9)
    status = text(secondary=True)
    elapsed = text(secondary=True)
    for widget in (finished_steps, stage, bar, status, elapsed):
        layout.addWidget(widget)
        widget.hide()
    layout.addStretch()
    log = QPlainTextEdit()
    log.setReadOnly(True)
    log.setFont(QFont("monospace"))
    log.setMinimumHeight(110)
    log.setMaximumBlockCount(5000)
    log.hide()
    layout.addWidget(log, 1)
    buttons = QHBoxLayout()
    details = QPushButton("Show details")
    details.setObjectName("link")
    details.setFlat(True)
    details.setCheckable(True)
    remove = QPushButton("Uninstall…")
    close = QPushButton("Close")
    stop = QPushButton("Stop")
    stop.hide()
    install = QPushButton("Install")
    install.setObjectName("primary")
    install.setDefault(True)
    buttons.addWidget(details)
    buttons.addStretch()
    for button in (remove, close, stop, install):
        buttons.addWidget(button)
    layout.addLayout(buttons)

    def toggle_details(show):
        details.setText("Hide details" if show else "Show details")
        log.setVisible(show)
        root.resize(root.width(), root.sizeHint().height())

    def check_space():
        if root.has_asgard:
            description.setText("Setup reuses your existing Android files when possible." if android.isChecked() else
                                "Your existing Asgard installation won’t be updated.")
        else:
            description.setText("Asgard adds a game library. The first setup downloads Android (1.1 GB) and unpacks it."
                                if android.isChecked() else "Skip the Android download and run ARM64 Linux apps from a terminal.")
        try:
            summary, low = space_estimate(folder.text(), android.isChecked())
        except (OSError, RuntimeError) as error:
            space.setText(f"Couldn’t check disk space. {error}")
            return True
        space.setText(("Low disk space. " if low else "") + summary)
        return low

    def refresh():
        prefix = folder.text()
        try:
            if not prefix.strip():
                raise ValueError("Choose an install folder.")
            found = survey(prefix)
            notes = other_installs(prefix)
        except (OSError, ValueError, RuntimeError) as error:
            install.setEnabled(False)
            remove.hide()
            space.setText(str(error))
            return None
        kind = found["state"]
        action = {"new": "Install", "outdated": "Update", "source": "Update", "current": "Reinstall",
                  "newer": "Downgrade"}[kind]
        title.setText(f"{action} Bifrost")
        if kind == "new":
            version.setText(f"Version {VERSION}  ·  No administrator password needed")
        else:
            installed = found.get("installed", "Source or package install")
            change = f"{installed}  →  {VERSION}" if installed != VERSION else f"Version {VERSION} is installed"
            version.setText(f"{change}\nYour games and saves stay in place.")
        install.setText(action)
        install.setEnabled(True)
        remove.setVisible(kind != "new")
        root.has_asgard = kind != "new" and found["asgard"]
        if root.prefix != prefix:
            root.prefix = prefix
            (android if found["asgard"] and not args.no_asgard else emulator).setChecked(True)
        found["space_warning"] = check_space()
        log.setPlainText("\n".join([found["summary"], *notes]))
        details.setToolTip("\n".join(notes))
        return found

    def choose():
        chosen = QFileDialog.getExistingDirectory(root, "Install folder", folder.text())
        if chosen:
            folder.setText(chosen)
            refresh()

    def show_progress(line):
        match = re.search(r"\[=*>? *\]\s*(\d+)%\s*(.*)", line)
        if match:
            bar.setRange(0, 100)
            bar.setValue(int(match[1]))
            line = f"{match[1]}%  ·  {match[2].replace('  ', '  ·  ')}"
        else:
            bar.setRange(0, 0)
        status.setText(line)
        status.setVisible(bool(line))

    def show_steps(failed=False):
        finished_steps.setText(steps.text(failed))
        finished_steps.setVisible(bool(finished_steps.text()))
        layout.activate()  # the labels' new heights, before the window follows them
        root.resize(root.width(), max(root.height(), root.sizeHint().height()))

    def begin_step(title):
        steps.begin(title)
        stage.setText(title)
        show_steps()

    clock = QTimer(root)
    clock.setInterval(1000)

    def tick():
        elapsed.setText(f"{duration(time.monotonic() - started)} elapsed")

    def start(uninstall):
        nonlocal started
        if root.worker is not None:
            return
        found = refresh()
        if not found:
            return
        question = ""
        if uninstall:
            question = f"Remove Bifrost from {folder.text()}?\n\nInstalled Android games and saves will stay on this PC."
        elif found["state"] in ("current", "newer"):
            question = found["summary"] + "\n\n" + QUESTIONS[found["state"]][0]
        if question and QMessageBox.question(root, "Uninstall" if uninstall else title.text(), question,
                                             defaultButton=QMessageBox.StandardButton.No) != QMessageBox.StandardButton.Yes:
            return
        if not uninstall and found["space_warning"] and QMessageBox.warning(
                root, "Check disk space", space.text() + "\n\nCached files may reduce the space required. Continue?",
                QMessageBox.StandardButton.Yes | QMessageBox.StandardButton.No,
                QMessageBox.StandardButton.No) != QMessageBox.StandardButton.Yes:
            return
        worker = root.worker = Worker(folder.text(), android.isChecked(), uninstall, root.has_asgard)
        worker.line.connect(log.appendPlainText)
        worker.phase.connect(begin_step)
        worker.progress.connect(show_progress)
        worker.finished.connect(done)
        for widget in (setup, install, remove, close):
            widget.hide()
        for widget in (stage, bar, elapsed, stop):
            widget.show()
        title.setText("Removing Bifrost" if uninstall else
                      "Installing Bifrost" if found["state"] == "new" else "Updating Bifrost")
        version.setText(str(worker.installer.prefix))
        steps.clear()
        stage.setText("Starting…")
        show_steps()
        show_progress("")
        started = time.monotonic()
        tick()
        clock.start()
        root.resize(root.width(), max(280, root.sizeHint().height()))
        worker.start()

    def cancel():
        if root.worker is None:
            return
        stop.setEnabled(False)
        stop.setText("Stopping…")
        root.worker.installer.cancel()

    def launch():
        try:
            env = {k: v for k, v in os.environ.items() if k not in ("APPDIR", "APPIMAGE", "ARGV0", "OWD")}
            subprocess.Popen([str(root.launcher), "launcher"], env=env, start_new_session=True,
                             stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        except OSError as error:
            QMessageBox.warning(root, "Couldn’t open Asgard", str(error))
            return
        root.close()

    def done():
        worker = root.worker
        root.worker = None
        clock.stop()
        for widget in (stop, bar, elapsed):
            widget.hide()
        stop.setEnabled(True)
        stop.setText("Stop")
        close.show()
        status.show()
        if worker.stopped or worker.error:
            title.setText("Setup stopped" if worker.stopped else "Setup interrupted")
            stage.setText(worker.error or "You can resume setup later.")
            show_steps(failed=True)
            status.setText("Open details for the full log." if worker.removing else
                           "Start again to resume downloads. Open details for the full log.")
            setup.show()
            install.show()
            remove.setVisible((worker.installer.prefix / RECORD).exists())
            if worker.error:
                log.appendPlainText(worker.error)
        elif worker.removing:
            title.setText("Bifrost removed")
            finished_steps.hide(); stage.hide()
            status.setText("Your Android games and saves are still on this PC.")
        else:
            title.setText("Bifrost is ready")
            finished_steps.hide(); stage.hide()
            if worker.installer.asgard and worker.updating:
                status.setText("Your games and saves are in place. Close and reopen Asgard to use this version.")
            elif worker.installer.asgard:
                status.setText("Open Asgard to add a game or pick up where you left off.")
                root.launcher = worker.installer.prefix / "bin/asgard"
                install.setText("Launch Asgard")
                install.clicked.disconnect()
                install.clicked.connect(launch)
                install.show()
            else:
                status.setText(f"Run ARM64 Linux apps with {worker.installer.prefix / 'bin/bifrost-emu'}.")
        worker.deleteLater()
        root.resize(root.width(), root.sizeHint().height())

    started = 0
    browse.clicked.connect(choose)
    folder.editingFinished.connect(refresh)
    android.toggled.connect(check_space)
    details.toggled.connect(toggle_details)
    install.clicked.connect(lambda: start(False))
    remove.clicked.connect(lambda: start(True))
    stop.clicked.connect(cancel)
    close.clicked.connect(root.close)
    clock.timeout.connect(tick)
    refresh()
    root.resize(570, root.sizeHint().height())
    root.show()
    code = application.exec()
    if root.worker is not None:  # the desktop session can exit without a close event
        root.worker.installer.cancel()
        root.worker.wait()
    # Destroy the widgets before Qt shuts down.
    import shiboken6
    shiboken6.delete(root)
    return code


def main():
    parser = argparse.ArgumentParser(description="Install or update bifrost-emu and Asgard from this AppImage.")
    parser.add_argument("--prefix", default=str(Path.home() / ".local"), help="where to install (default ~/.local)")
    parser.add_argument("--no-asgard", action="store_true", help="the emulator only, without Android apps")
    parser.add_argument("--cli", action="store_true", help="use the terminal even when a display is available")
    parser.add_argument("--yes", action="store_true",
                        help="install or update without asking (terminal mode); never reinstalls or downgrades")
    parser.add_argument("--uninstall", action="store_true", help="remove what this installer put in the prefix")
    args = parser.parse_args()
    graphical = not args.cli and (os.environ.get("WAYLAND_DISPLAY") or os.environ.get("DISPLAY"))
    return window(args) if graphical else terminal(args)


if __name__ == "__main__":
    sys.exit(main())
