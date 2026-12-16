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
            return dict(state="current", asgard=asgard, summary=f"bifrost-emu {theirs} is installed here and up to date.")
        if record.get("committed", 0) > BUILD.get("committed", 0):
            return dict(state="newer", asgard=asgard,
                        summary=f"bifrost-emu {theirs} is installed here, which is newer than this AppImage ({mine}).")
        return dict(state="outdated", asgard=asgard,
                    summary=f"bifrost-emu {theirs} is installed here and out of date: this AppImage has {mine}.")
    if asgard or (prefix / "bin/bifrost-emu").is_file():
        what = f"made from source ({source_revision})" if source_revision else "made from source or another installer"
        return dict(state="source", asgard=asgard,
                    summary=f"An install {what} is here. Update replaces it with this AppImage's {mine}.")
    return dict(state="new", asgard=True, summary=f"Nothing is installed here yet. This installs bifrost-emu {mine}.")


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


class Installer:
    """The steps, shared by the window and the terminal. `log(text)` gets whole lines, `status(text)` the latest
    progress line of a running step (a download's percentage)."""

    def __init__(self, prefix, asgard, log=print, status=None):
        self.prefix, self.asgard = Path(prefix).expanduser().resolve(), asgard
        self.log, self.status = log, status or (lambda text: None)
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
        """Start a phase: a line in plain words, so the log says what is happening and not only which script runs."""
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

    def install_runtime(self):
        record = load_json(self.prefix / RECORD, {})
        complete = all((self.runtime / part).is_dir() for part in ("python", "java", "tools"))
        if complete and BUILD.get("runtime") and record.get("runtime") == BUILD.get("runtime"):
            self.log("The bundled Python, Java and tools are unchanged")
            return
        self.log(f"Installing the bundled Python, Java and tools in {self.runtime}")
        for part in ("python", "java", "tools"):
            replace_tree(RUNTIME / part, self.runtime / part)

    def install_asgard(self):
        stage = stage_dir()
        self.step(f"Setting up Asgard, the Android layer, in {stage}")
        self.log(f"  The LineageOS system image is downloaded once and kept in {cache_home() / 'bifrost/android-media'}.")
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
        installed = self.prefix / "share/bifrost/asgard"
        if (installed / ".asgard-install").is_file():
            for part in REUSED:
                if (installed / part).is_dir() and not (stage / part).exists():
                    self.log(f"Starting from the installed {part}")
                    (stage / part).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copytree(installed / part, stage / part, symlinks=True)
        python = RUNTIME / "python/bin/python3"
        self.run(python, "Tools/Android/android_framework.py", "--replace-obsolete", cwd=stage,
                 title="The Android system image and framework (the first install downloads about 1.1 GB)")
        if not (stage / "build/android-art/rootfs/bifrost-art.json").is_file():
            self.run(python, "Tools/Android/android_art.py", "--replace-obsolete", cwd=stage,
                     title="Building the Android runtime (ART)")
        self.run(python, "Tools/Android/android_microg.py", cwd=stage,
                 title="Downloading microG, the replacement for Google's services")
        self.run(python, "Scripts/Setup/install-asgard.py", "--prefix", self.prefix, "--no-build", cwd=stage,
                 title=f"Copying Asgard into {self.prefix / 'share/bifrost/asgard'}")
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
    from PySide6.QtCore import QObject, QThread, QTimer, Signal, Slot
    from PySide6.QtGui import QFont, QIcon
    from PySide6.QtWidgets import (QApplication, QCheckBox, QFileDialog, QHBoxLayout, QLabel, QLineEdit, QMessageBox,
                                   QPlainTextEdit, QProgressBar, QPushButton, QVBoxLayout, QWidget)

    class Worker(QObject):
        line, progress, finished, stopped = Signal(str), Signal(str), Signal(str), Signal()

        def __init__(self, prefix, asgard, uninstall):
            super().__init__()
            # Built here, not in work(): the window needs it to stop a run from its own thread.
            self.installer = Installer(prefix, asgard, log=self.line.emit, status=self.progress.emit)
            self.removing = uninstall

        def cancel(self):
            self.installer.cancel()

        def work(self):
            try:
                self.installer.uninstall() if self.removing else self.installer.install()
            except Cancelled:  # the Stop button: not a failure, and nothing is half-written that a rerun cannot fix
                self.stopped.emit()
                return
            except (OSError, RuntimeError, subprocess.SubprocessError) as error:  # a slot must not raise
                self.finished.emit(str(error))
                return
            self.finished.emit("")

    application = QApplication(sys.argv[:1])
    application.setApplicationName("Bifrost installer")
    application.setWindowIcon(QIcon(str(APPDIR / "bifrost-emu-icon.svg")))
    root = QWidget()
    root.setWindowTitle(f"Install bifrost-emu {VERSION}")
    layout = QVBoxLayout(root)
    intro = QLabel(f"<b>bifrost-emu {label(VERSION, BUILD.get('revision'))}</b><br>Runs ARM64 Linux programs and Android "
                   "apps on this PC. Everything goes into the folder below; no administrator password is needed.")
    intro.setWordWrap(True)
    layout.addWidget(intro)
    row = QHBoxLayout()
    row.addWidget(QLabel("Install in"))
    folder = QLineEdit(str(Path(args.prefix).expanduser()))
    row.addWidget(folder, 1)
    browse = QPushButton("Choose…")
    row.addWidget(browse)
    layout.addLayout(row)
    found_label = QLabel()
    found_label.setWordWrap(True)
    layout.addWidget(found_label)
    asgard = QCheckBox("Android apps (Asgard): the first install downloads the LineageOS image, about 1.1 GB, and needs "
                       "about 1.3 GB of disk")
    asgard.setChecked(not args.no_asgard)
    layout.addWidget(asgard)
    status = QLabel("")
    elapsed = QLabel("")
    bar = QProgressBar()
    bar.setTextVisible(False)
    bar.hide()                      # shown while something runs
    log = QPlainTextEdit()
    log.setReadOnly(True)
    log.setFont(QFont("monospace"))
    log.setMinimumSize(680, 240)
    clock = QTimer(root)
    clock.setInterval(1000)
    layout.addWidget(bar)
    line = QHBoxLayout()
    line.addWidget(status, 1); line.addWidget(elapsed)
    layout.addLayout(line); layout.addWidget(log, 1)
    buttons = QHBoxLayout()
    remove = QPushButton("Uninstall")
    close = QPushButton("Close")
    stop = QPushButton("Stop")
    stop.setEnabled(False)          # only while something runs
    install = QPushButton("Install")
    install.setDefault(True)
    buttons.addWidget(remove); buttons.addStretch(1)
    buttons.addWidget(close); buttons.addWidget(stop); buttons.addWidget(install)
    layout.addLayout(buttons)
    state = {}

    def show_progress(text):
        """The step's latest line: a download fills the bar, a step without one keeps it moving."""
        status.setText(text)
        percent = re.search(r"(\d+)%", text)
        if percent:
            bar.setRange(0, 100)
            bar.setValue(int(percent.group(1)))
        else:
            bar.setRange(0, 0)

    def show_elapsed():
        if state.get("started") is not None:
            elapsed.setText(f"{duration(time.monotonic() - state['started'])} elapsed")

    clock.timeout.connect(show_elapsed)

    def refresh():
        """Look at the chosen folder again: what is there decides the main button."""
        found = state["found"] = survey(folder.text())
        notes = "".join("<br>" + note for note in other_installs(folder.text()))
        found_label.setText(f"<b>{found['summary']}</b>{notes}")
        install.setText({"new": "Install", "outdated": "Update", "source": "Update", "current": "Reinstall",
                         "newer": "Install anyway"}[found["state"]])
        remove.setEnabled(found["state"] != "new")
        if found["state"] != "new":
            asgard.setChecked(found["asgard"] and not args.no_asgard)

    def choose():
        chosen = QFileDialog.getExistingDirectory(root, "Install in", folder.text())
        if chosen:
            folder.setText(chosen)
            refresh()

    class Receiver(QObject):
        """Lives in the window's thread, so the worker's signals arrive here and not in the worker's thread: Qt
        widgets may only be touched in the thread that owns them."""

        @Slot(str)
        def show_progress(self, text):
            show_progress(text)

        @Slot(str)
        def finished(self, error):
            done(error, self.removing)

        @Slot()
        def stopped(self):
            done("", self.removing, stopped=True)

    def start(uninstall):
        if uninstall and QMessageBox.question(
                root, "Uninstall", f"Are you sure you want to uninstall bifrost-emu and Asgard from {folder.text()}?\n\n"
                "Installed Android apps and saves are kept.") != QMessageBox.StandardButton.Yes:
            return
        if not uninstall and state["found"]["state"] == "newer" and QMessageBox.question(
                root, "Older version", f"{state['found']['summary']} Install this older version anyway?"
                ) != QMessageBox.StandardButton.Yes:
            return
        if not uninstall and state["found"]["state"] == "current" and QMessageBox.question(
                root, "Reinstall", f"{state['found']['summary']}\n\nAre you sure you want to reinstall it?"
                ) != QMessageBox.StandardButton.Yes:
            return
        for widget in (install, remove, close, browse, folder, asgard):
            widget.setEnabled(False)
        stop.setEnabled(True)
        bar.setRange(0, 0)
        bar.show()
        log.clear()
        state["started"] = time.monotonic()
        elapsed.setText("0:00 elapsed")
        clock.start()
        thread, worker = QThread(), Worker(folder.text(), asgard.isChecked(), uninstall)
        receiver = state["receiver"] = Receiver()
        receiver.removing = uninstall
        worker.moveToThread(thread)
        worker.line.connect(log.appendPlainText)
        worker.progress.connect(receiver.show_progress)
        worker.finished.connect(receiver.finished)
        worker.stopped.connect(receiver.stopped)
        worker.finished.connect(thread.quit)
        worker.stopped.connect(thread.quit)
        thread.started.connect(worker.work)
        state.update(thread=thread, worker=worker)
        thread.start()

    def done(error, uninstall, stopped=False):
        bar.hide()
        status.setText("")
        clock.stop()
        state["started"] = None
        elapsed.setText("")
        stop.setEnabled(False)
        for widget in (install, remove, close, browse, folder, asgard):
            widget.setEnabled(True)
        refresh()
        if stopped:
            QMessageBox.information(root, "Stopped", "The install was stopped partway through. Start it again to carry "
                                    "on: what was already downloaded is kept.")
        elif error:
            QMessageBox.warning(root, "Not finished", f"{error}\n\nYou can run the installer again: downloads resume.")
        elif not uninstall:
            QMessageBox.information(root, "Done", "bifrost-emu is installed and up to date."
                                    + (" Open 'Bifrost Android apps' from the application menu to add apps."
                                       if asgard.isChecked() else ""))

    browse.clicked.connect(choose)
    folder.editingFinished.connect(refresh)
    install.clicked.connect(lambda: start(False))
    remove.clicked.connect(lambda: start(True))
    stop.clicked.connect(lambda: state["worker"].cancel())
    close.clicked.connect(root.close)
    refresh()
    root.show()
    code = application.exec()
    if state.get("thread") is not None and state["thread"].isRunning():
        state["thread"].wait()
    # Delete the window while the application still exists: left to Python's teardown order, Qt can be destroyed first
    # and the process crashes on the way out.
    import shiboken6
    state.clear()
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
