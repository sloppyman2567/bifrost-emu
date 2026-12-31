"""The installer the AppImage runs: puts bifrost-emu and, if chosen, Asgard (Android apps) under a prefix, ~/.local by
default, or updates what is already there. Asgard needs the LineageOS image: it is downloaded and unpacked in a staging
copy of the Asgard tree under ~/.cache/bifrost, and then installed by Scripts/Setup/install-asgard.py like a checkout's.

The AppImage carries everything it runs: its own Python with PySide6 for this window and the app library, a Java runtime
for apksigner, debugfs and readelf for the image. They go to <prefix>/share/bifrost/runtime, where the `asgard` command
and Scripts/Android/android_paths.py look for them.

An install this AppImage made is recorded in <prefix>/share/bifrost/appimage-install.json (commit, commit date, stamps of
the runtime and of Asgard; BUILD.json in the AppImage holds its own). An update leaves Asgard alone when its stamp is the
same. Otherwise it starts the staging tree from the installed Android framework, ART and microG, so the image is downloaded
again only when the scripts pin another one. The runtime is copied again only when its stamp changed.

The window works with a gamepad, through the app library's own android_gamepad.py, and with the arrow keys, Enter and Esc,
which is what Steam sends for a Steam Deck's buttons on the desktop. It asks its questions in the same window: Steam's Game
Mode shows one window at a time.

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
ICONS = "share/icons/hicolor/scalable/apps"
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


def write_json(path, value):
    """Replace `path` whole, so that nobody reads half of it."""
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_name(path.name + ".new")
    temporary.write_text(json.dumps(value) + "\n")
    os.replace(temporary, path)


def asgard_stamp(tree):
    """A fingerprint of the Asgard files in `tree`; build-appimage.sh puts the payload's in BUILD.json. Two releases with the
    same one carry the same Asgard. The adapters' manifest also has a digest of what they were built from, which includes
    Bifrost's version number: that field is left out, or no two releases would ever be the same."""
    stamp, tree = hashlib.sha256(), Path(tree)
    for path in sorted(tree.rglob("*")):
        name = path.relative_to(tree).as_posix()
        if "__pycache__" in name or (path.is_dir() and not path.is_symlink()):
            continue
        if path.is_symlink():
            content = "-> " + os.readlink(path)
        elif name == "build/android-adapters/adapters.json":
            content = json.dumps({**json.loads(path.read_text()), "inputs": None}, sort_keys=True)
        else:
            with path.open("rb") as stream:
                content = hashlib.file_digest(stream, "sha256").hexdigest() + " x" * os.access(path, os.X_OK)
        stamp.update(f"{name}\0{content}\n".encode())
    return stamp.hexdigest()[:16]


def asgard_unchanged(prefix):
    """Whether an update can leave the Asgard in `prefix` as it is: this AppImage put it there, whole, and carries the same
    one. Installing the same build again copies it anyway, which is how to repair it."""
    record, marker = load_json(prefix / RECORD, {}), load_json(prefix / ASGARD_MARKER, {})
    pair = (marker.get("emulator") or {}).get("sha256")      # the emulator that Asgard was installed with
    return bool(BUILD.get("asgard_stamp") and record.get("asgard_stamp") == BUILD["asgard_stamp"]
                and record.get("revision") != BUILD.get("revision")
                and marker.get("complete") and not marker.get("source_revision")
                and pair and pair == record.get("emulator"))


def label(version, revision):
    return f"{version} ({revision})" if revision else version


def duration(seconds):
    minutes, seconds = divmod(int(seconds), 60)
    hours, minutes = divmod(minutes, 60)
    return f"{hours}:{minutes:02d}:{seconds:02d}" if hours else f"{minutes}:{seconds:02d}"


def survey(prefix):
    """What is installed in `prefix` and how this AppImage compares: state is new, current, outdated, newer (the install
    is newer than this AppImage) or source (made from a checkout or a package; it cannot be dated without git).
    unchanged: the Asgard there is the one this AppImage carries, so an update leaves it alone."""
    prefix = Path(prefix).expanduser()
    record = load_json(prefix / RECORD, None)
    asgard = (prefix / ASGARD_MARKER).is_file()
    unchanged = asgard_unchanged(prefix)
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
            return dict(installed=record.get("version", "?"), state="current", asgard=asgard, unchanged=unchanged,
                        summary=f"bifrost-emu {theirs} is installed here and up to date.")
        if record.get("committed", 0) > BUILD.get("committed", 0):
            return dict(installed=record.get("version", "?"), state="newer", asgard=asgard, unchanged=unchanged,
                        summary=f"bifrost-emu {theirs} is installed here, which is newer than this AppImage ({mine}).")
        return dict(installed=record.get("version", "?"), state="outdated", asgard=asgard, unchanged=unchanged,
                    summary=f"bifrost-emu {theirs} is installed here and out of date: this AppImage has {mine}.")
    if asgard or (prefix / "bin/bifrost-emu").is_file():
        what = f"made from source ({source_revision})" if source_revision else "made from source or another installer"
        return dict(state="source", asgard=asgard, unchanged=unchanged,
                    summary=f"An install {what} is here. Update replaces it with this AppImage's {mine}.")
    return dict(state="new", asgard=True, unchanged=False, summary=f"Nothing is installed here yet. This installs bifrost-emu {mine}.")


def space_estimate(prefix, asgard):
    """Conservative first-install budgets, in decimal GB. Updates can reuse cached files.
    Combine the budgets only if the destination and staging area share a filesystem.
    """
    # The bundled runtime takes about 0.5 GB, installed Asgard another 1.3 GB.
    # Setup also keeps the download, its unpacked image and a staged Android tree: a first install with the Android pack
    # peaked at 3.1 GB in all. The whole LineageOS image (1.1 GB, 2.4 GB unpacked), which setup takes when GitHub fails,
    # needs a little more than this budget.
    locations = [(Path(prefix).expanduser(), 2 if asgard else 0.6)]
    if asgard:
        locations.append((stage_dir(), 3))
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
        self.kept_asgard = self.new_runtime = False      # what install() did, for the closing message

    @property
    def runtime(self):
        return self.prefix / "share/bifrost/runtime"

    def environment(self):
        """What the provisioning scripts find on PATH: the bundled tools, Java and Python first."""
        tools = [RUNTIME / "tools/bin", RUNTIME / "java/bin", RUNTIME / "python/bin"]
        # GIT_DIR: install-asgard.py records the checkout's git revision, and git would find any repository above the
        # staging tree (a home kept in git); an install from here has none.
        # BIFROST_MEDIA_CACHE: the Android image is kept in the user's cache, not in the staging tree that is deleted
        # after an install, so an install that needs it again resumes instead of starting over.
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
        self.new_runtime = True
        self.step("Copying Python, Java and the setup tools")
        self.log(f"Installing them in {self.runtime}")
        for part in ("python", "java", "tools"):
            replace_tree(RUNTIME / part, self.runtime / part)

    def install_asgard(self):
        stage, installed = stage_dir(), self.prefix / "share/bifrost/asgard"
        update = (installed / ".asgard-install").is_file()
        stamp = BUILD.get("asgard_stamp")
        same = stamp and load_json(self.prefix / RECORD, {}).get("asgard_stamp") == stamp      # a repair, not an update
        name = "Asgard (Android app library)"
        title = f"{'Reinstalling' if same else 'Updating'} {name}" if update else f"Installing {name}"
        self.step(title if update else "Copying Asgard's setup files")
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
                 title=title)
        self.check_stopped()
        self.write_entry()
        self.log(f"Removing the staging copy in {stage}")
        shutil.rmtree(stage, ignore_errors=True)

    def keep_asgard(self):
        """Leave Asgard's files alone, and note in its marker that it now belongs with the new emulator: `asgard` warns when
        the two are of different installs (Scripts/Android/android_pairing.py)."""
        self.log("Asgard hasn't changed in this version, so it stays as it is.")
        binary, marker = self.prefix / "bin/bifrost-emu", self.prefix / ASGARD_MARKER
        write_json(marker, {**load_json(marker, {}), "emulator": {"sha256": file_sha256(binary), "path": str(binary)}})
        self.write_entry()

    def write_entry(self):
        icon = self.prefix / ICONS / "bifrost-asgard.svg"
        replace_file(PAYLOAD / "asgard/Scripts/Android/asgard-icon.svg", icon)
        (self.prefix / ICONS / "bifrost-emu.svg").unlink(missing_ok=True)      # the entry's icon before 2.6.0
        entry = data_home() / "applications" / ENTRY
        entry.parent.mkdir(parents=True, exist_ok=True)
        entry.write_text("[Desktop Entry]\nType=Application\nName=Asgard\n"
                         "Comment=Install and open Android apps with Bifrost\n"
                         f"Exec={self.prefix / 'bin/asgard'} launcher\nIcon={icon}\nTerminal=false\n"
                         "Categories=Game;Emulator;\n")
        self.log(f"Added '{entry.stem}' to the application menu")

    def write_record(self):
        # An older Asgard that was left out of this update keeps no stamp: the next update brings it along whole.
        stamp = BUILD.get("asgard_stamp") if self.asgard or self.kept_asgard else None
        write_json(self.prefix / RECORD, {**BUILD, "asgard": self.asgard or (self.prefix / ASGARD_MARKER).is_file(),
                                          "asgard_stamp": stamp,
                                          "emulator": file_sha256(self.prefix / "bin/bifrost-emu"),
                                          "updated_at": int(time.time())})

    def install(self):
        self.check_stopped()
        self.step("Updating Bifrost" if (self.prefix / "bin/bifrost-emu").is_file() else "Installing Bifrost")
        self.check_prefix()
        self.kept_asgard = asgard_unchanged(self.prefix)
        self.install_emulator()
        self.check_stopped()
        self.install_runtime()
        if self.kept_asgard:
            self.keep_asgard()
        elif self.asgard:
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
                     self.prefix / ICONS / "bifrost-asgard.svg", self.prefix / ICONS / "bifrost-emu.svg"):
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
    if found["unchanged"]:
        print("Asgard (Android apps) hasn't changed in this version, so it stays as it is.")
    elif installer.asgard:
        print("Asgard (Android apps) is included" + (": the first install downloads Android's files, about 350 MB."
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


def gamepad_module():
    """The app library's gamepad control, from the Asgard this AppImage carries, or None."""
    sys.path.insert(0, str(PAYLOAD / "asgard/Scripts/Android"))
    try:
        import android_gamepad
    except ImportError as error:
        print(f"Gamepad control is off: {error}", file=sys.stderr)
        return None
    return android_gamepad


def window(args):
    from PySide6.QtCore import QEvent, QObject, Qt, QThread, QTimer, Signal
    from PySide6.QtGui import QFont, QIcon
    from PySide6.QtWidgets import (QApplication, QFileDialog, QHBoxLayout, QLabel, QLineEdit, QPlainTextEdit,
                                   QProgressBar, QPushButton, QRadioButton, QVBoxLayout, QWidget)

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
        has_asgard = keeps_asgard = False
        pad_reader = None       # android_gamepad.connect sets it

        def closeEvent(self, event):
            if self.worker is not None:
                event.ignore()  # Stop first. Never destroy a running installer thread.
            else:
                super().closeEvent(event)

        def resizeEvent(self, event):
            side = max(26, (self.width() - 720) // 2)      # a readable column in a wide window
            layout.setContentsMargins(side, 24, side, 20)
            super().resizeEvent(event)

        def pad_action(self, action):
            return steer(action, "pad")

        def pad_status(self, name):
            show_hints()
            if name and self.worker is None and not decline.isVisible():
                focus_main()

    class Keys(QObject):
        """The pad's steering for the arrow keys, Enter and Esc."""
        actions = {Qt.Key.Key_Up: "up", Qt.Key.Key_Down: "down", Qt.Key.Key_Left: "left", Qt.Key.Key_Right: "right",
                   Qt.Key.Key_Return: "accept", Qt.Key.Key_Enter: "accept", Qt.Key.Key_Escape: "back"}

        def eventFilter(self, watched, event):
            if event.type() != QEvent.Type.KeyPress:
                return False
            action = self.actions.get(Qt.Key(event.key()))
            if action is None or (watched is folder and action in ("left", "right", "accept")):
                return False
            if event.isAutoRepeat() and action in ("accept", "back"):
                return True
            return steer(action, "key")

    application = QApplication(sys.argv[:1])
    application.setApplicationName("Bifrost installer")
    pads = gamepad_module()
    playing = pads is not None and pads.in_game_mode()
    if playing:         # read from a sofa, or on a small screen
        font = application.font()
        font.setPointSizeF(font.pointSizeF() * 1.3)
        application.setFont(font)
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

    question = text()
    question.hide()
    layout.addWidget(question)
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
    decline = QPushButton("Cancel")
    agree, install = QPushButton(), QPushButton("Install")
    for button in (agree, install):
        button.setObjectName("primary")
    for button in (stop, decline, agree):
        button.hide()
    install.setDefault(True)
    buttons.addWidget(details)
    buttons.addStretch()
    bottom = (details, remove, close, stop, decline, agree, install)
    for button in bottom[1:]:
        buttons.addWidget(button)
    layout.addLayout(buttons)
    hints = text(secondary=True)
    hints.setAlignment(Qt.AlignmentFlag.AlignRight)
    hints.hide()
    layout.addWidget(hints)

    def fit(least=0):
        """The height follows what the window shows. Full screen keeps its size."""
        if not root.isFullScreen():
            root.resize(root.width(), max(least, root.sizeHint().height()))

    def usable(widget):
        return widget.isVisible() and widget.isEnabled()

    def focus_main():
        """Put the focus on the button people want next. While something runs that is not Stop, which a second press of the
        button that started it would hit."""
        for button in (decline, install, close, details):
            if usable(button):
                button.setFocus(Qt.FocusReason.OtherFocusReason)
                break
        show_hints()

    def show_hints():
        reader = root.pad_reader
        hints.setVisible(bool(reader and reader.connected))
        if hints.isVisible():
            back = "Cancel" if decline.isVisible() else "" if root.worker else "Close"
            hints.setText(reader.label(pads.SOUTH, "A") + "  Select"
                          + (f"      {reader.label(pads.EAST, 'B')}  {back}" if back else ""))

    pressed = ("", "", 0.0)

    def steer(action, source):
        """What a pad action, or the key that stands for it, does here. True when it was for this window: a file dialog in
        front of it gets the keys itself."""
        nonlocal pressed
        if application.activePopupWidget() or application.activeModalWidget():
            return False
        # On a Steam Deck's desktop one press can come twice, as Steam's key and from the pad itself.
        last, pressed = pressed, (action, source, time.monotonic())
        if last[0] == action and last[1] != source and pressed[2] - last[2] < 0.1:
            return True
        rows = [row for row in ([android], [emulator], [browse], [*bottom]) if any(map(usable, row))]
        focus = application.focusWidget()
        focus = browse if focus is folder else focus
        at = next((index for index, row in enumerate(rows) if focus in row and usable(focus)), None)
        if action == "back":
            if decline.isVisible():
                decline.click()
            elif root.worker is None:
                root.close()
        elif action in ("page_up", "page_down"):
            bar = log.verticalScrollBar()
            bar.setValue(bar.value() + (1 if action == "page_down" else -1) * bar.pageStep())
        elif at is None:
            if action in ("accept", "up", "down", "left", "right"):
                focus_main()
        elif action == "accept":
            focus.click()
        elif action in ("up", "down"):
            to = at + (1 if action == "down" else -1)
            if to == len(rows) - 1 and to != at:
                focus_main()
            elif 0 <= to < len(rows):
                rows[to][0].setFocus(Qt.FocusReason.TabFocusReason)
        elif action in ("left", "right"):
            row = [widget for widget in rows[at] if usable(widget)]
            to = row.index(focus) + (1 if action == "right" else -1)
            if 0 <= to < len(row):
                row[to].setFocus(Qt.FocusReason.TabFocusReason)
        return True

    def toggle_details(show):
        details.setText("Hide details" if show else "Show details")
        log.setVisible(show)
        fit()

    def check_space():
        if root.keeps_asgard:
            description.setText("Asgard hasn’t changed in this version, so only Bifrost is updated.")
        elif root.has_asgard:
            description.setText("Setup reuses your existing Android files when possible." if android.isChecked() else
                                "Your existing Asgard installation won’t be updated.")
        else:
            description.setText("Asgard adds a game library. The first setup downloads Android (350 MB) and unpacks it."
                                if android.isChecked() else "Skip the Android download and run ARM64 Linux apps from a terminal.")
        try:
            summary, low = space_estimate(folder.text(), android.isChecked() and not root.keeps_asgard)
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
        root.keeps_asgard = found["unchanged"]
        if root.prefix != prefix:
            root.prefix = prefix
            (android if found["asgard"] and not args.no_asgard else emulator).setChecked(True)
        found["space_warning"] = check_space()
        log.setPlainText("\n".join([found["summary"], *notes]))
        details.setToolTip("\n".join(notes))
        return found

    def choose():
        options = QFileDialog.Option.ShowDirsOnly
        if playing or (root.pad_reader and root.pad_reader.connected):     # a pad cannot reach into the desktop's own dialog
            options |= QFileDialog.Option.DontUseNativeDialog
        chosen = QFileDialog.getExistingDirectory(root, "Install folder", folder.text(), options)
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
        fit(root.height())

    def begin_step(title):
        steps.begin(title)
        stage.setText(title)
        show_steps()

    clock = QTimer(root)
    clock.setInterval(1000)

    def tick():
        elapsed.setText(f"{duration(time.monotonic() - started)} elapsed")

    answer = None

    def ask(words, yes, go):
        """Ask in this window, not in one of its own (see the top of this file). `go` runs when the answer is yes."""
        nonlocal answer
        answer = go
        question.setText(words)
        agree.setText(yes)
        for widget in (setup, finished_steps, stage, status, details, remove, close, install):
            widget.hide()
        for widget in (question, decline, agree):
            widget.show()
        layout.activate()
        fit()
        focus_main()

    def settle(agreed):
        for widget in (question, decline, agree):
            widget.hide()
        for widget in (setup, details, close, install):
            widget.show()
        refresh()
        fit()
        focus_main()
        if agreed:
            answer()

    def start(uninstall):
        if root.worker is not None:
            return
        found = refresh()
        if not found:
            return
        doubts = []
        if uninstall:
            title.setText("Uninstall Bifrost")
            doubts.append(f"Remove Bifrost from {folder.text()}?\n\nInstalled Android games and saves will stay on this PC.")
        elif found["state"] in ("current", "newer"):
            doubts.append(found["summary"] + "\n\n" + QUESTIONS[found["state"]][0])
        if not uninstall and found["space_warning"]:
            doubts.append(space.text() + "\n\nCached files may reduce the space required. Continue?")
        if doubts:
            ask("\n\n".join(doubts), "Uninstall" if uninstall else install.text(), lambda: begin(uninstall, found))
        else:
            begin(uninstall, found)

    def begin(uninstall, found):
        nonlocal started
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
        fit(280)
        worker.start()
        focus_main()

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
            status.setText(f"Couldn’t open Asgard. {error}")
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
            if worker.installer.kept_asgard:
                status.setText("Asgard hasn’t changed in this version. "
                               + ("If it’s open, close and reopen it once. " if worker.installer.new_runtime else
                                  "Games you start from now on use the new Bifrost. ")
                               + "Your games and saves are in place.")
            elif worker.installer.asgard and worker.updating:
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
        fit()
        focus_main()

    started = 0
    browse.clicked.connect(choose)
    folder.editingFinished.connect(refresh)
    android.toggled.connect(check_space)
    details.toggled.connect(toggle_details)
    install.clicked.connect(lambda: start(False))
    remove.clicked.connect(lambda: start(True))
    stop.clicked.connect(cancel)
    decline.clicked.connect(lambda: settle(False))
    agree.clicked.connect(lambda: settle(True))
    close.clicked.connect(root.close)
    clock.timeout.connect(tick)
    keys = Keys(root)
    for widget in (android, emulator, folder, browse, *bottom):
        widget.installEventFilter(keys)
    refresh()
    root.resize(570, root.sizeHint().height())
    backend = pads.open_backend(PAYLOAD / "lib/bifrost") if pads else None
    if backend:
        pads.connect(root, application, backend)
    elif pads:
        print("Gamepad control is off: " + pads.STATUS["reason"], file=sys.stderr)
    root.showFullScreen() if playing else root.show()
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
