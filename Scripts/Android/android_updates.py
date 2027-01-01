"""Asgard updates come from tagged GitHub releases, never from a checkout's remote or arbitrary branch."""
from concurrent.futures import Future
from dataclasses import dataclass
import hashlib
import json
import logging
import os
from pathlib import Path
import platform
import re
import stat
import subprocess
import tempfile
import threading
import time
from http.client import HTTPException
from urllib.parse import urlsplit
from urllib.request import HTTPRedirectHandler, Request, build_opener

import android_pairing

PROJECT = "https://github.com/sloppyman2567/bifrost-emu"
RELEASES = PROJECT + "/releases"
API_RELEASES = "https://api.github.com/repos/sloppyman2567/bifrost-emu/releases?per_page=100"
GUIDE = "https://sloppyman2567.github.io/bifrost-emu/install/#update"
APPIMAGE_RECORD = "share/bifrost/appimage-install.json"
ASGARD_TREE = "share/bifrost/asgard"
SHA = r"[0-9a-f]{64}"
VERSION = re.compile(r"(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})\.(0|[1-9][0-9]{0,8})"
                     r"(?:-(alpha|beta|rc)(?:\.(0|[1-9][0-9]{0,8}))?)?")
MAX_INSTALLER = 1024 * 1024 * 1024
MAX_RELEASES = 4 * 1024 * 1024
CDN = {"release-assets.githubusercontent.com", "objects.githubusercontent.com"}
UPDATE_WORKER = threading.BoundedSemaphore(1)


class UpdateError(RuntimeError):
    pass


class Cancelled(UpdateError):
    pass


def version_key(version):
    match = VERSION.fullmatch(version) if isinstance(version, str) else None
    if match is None:
        return None
    major, minor, patch, stage, number = match.groups()
    return int(major), int(minor), int(patch), ("alpha", "beta", "rc", None).index(stage), int(number) if number is not None else -1


def read_record(path):
    try:
        if not stat.S_ISREG(path.lstat().st_mode):
            return {}
        with path.open("rb") as stream:
            record = json.loads(stream.read(32 * 1024))
        return record if isinstance(record, dict) else {}
    except (OSError, ValueError):
        return {}


@dataclass(frozen=True)
class Install:
    kind: str
    prefix: Path | None = None
    version: str | None = None
    revision: str | None = None
    emulator: str | None = None

    @property
    def directions(self):
        if self.kind == "system":
            return ("This copy is under /usr/local. In your source checkout, check for local edits and update from "
                    "the official repository. Build as yourself with make. Then run sudo make install and "
                    "sudo make install-asgard yourself. Asgard won't ask for an administrator password.")
        if self.kind == "package":
            return ("This copy belongs to a system prefix. Update Bifrost and Asgard through your package manager. "
                    "For the Debian packages, run asgard-setup after updating both.")
        if self.kind == "source":
            return ("This copy was built from source, so Asgard can't update it with the AppImage. Open a terminal in the folder you "
                    "built it in and run:\n\n    git pull\n    sh install.sh\n\nThen choose 2, which builds the new version with "
                    "Android. If you installed it another way, use that again.")
        if self.kind == "appimage":
            return "Use only an installer from the official release, at the same prefix."
        return ("Asgard couldn't verify how this copy was installed. Use your original install method. "
                "The launcher won't replace it.")


def owned(path):
    try:
        return path.resolve() == path and path.stat().st_uid == os.geteuid()
    except (OSError, RuntimeError):
        return False


def inspect_install(root, home=None):
    """Use the running Asgard's tree, not PATH, a different installed copy, or current working directory."""
    root = Path(root).absolute()
    home = Path(home or Path.home()).resolve()
    try:
        prefix = root.parents[2]
    except IndexError:
        return Install("unknown")
    if root != prefix / ASGARD_TREE:
        return Install("source" if (root / "Makefile").is_file() else "unknown")
    if prefix == Path("/usr/local"):
        return Install("system", prefix)
    if prefix == Path("/usr"):
        return Install("package", prefix)
    marker = read_record(root / android_pairing.MARKER)
    source_rev = marker.get("source_revision")
    if isinstance(source_rev, str) and re.fullmatch(r"[0-9a-f]{7,40}", source_rev):
        return Install("source", prefix, revision=source_rev)
    if (not prefix.is_relative_to(home) or os.geteuid() == 0 or not marker.get("complete")
            or marker.get("format") != 1 or source_rev is not None):
        return Install("unknown", prefix)
    record_file = prefix / APPIMAGE_RECORD
    record = read_record(record_file)
    revision, emulator = record.get("revision"), record.get("emulator")
    pair = marker.get("emulator")
    binary = prefix / "bin/bifrost-emu"
    runtime = prefix / "share/bifrost/runtime"
    try:
        python = (runtime / "python/bin/python3").resolve(strict=True)
    except (OSError, RuntimeError):
        return Install("unknown", prefix)
    required = (prefix, prefix / "bin", root, record_file, root / android_pairing.MARKER, binary,
                prefix / "bin/asgard", runtime, python)
    if (record.get("asgard") is True and version_key(record.get("version")) is not None
            and isinstance(revision, str) and re.fullmatch(r"[0-9a-f]{7,40}", revision)
            and isinstance(emulator, str) and re.fullmatch(SHA, emulator)
            and isinstance(pair, dict) and pair.get("sha256") == emulator
            and all(owned(path) for path in required) and python.is_relative_to(runtime)
            and all(path.is_file() and os.access(path, os.X_OK) for path in (binary, python, prefix / "bin/asgard"))
            and os.access(prefix / "bin", os.W_OK) and os.access(record_file.parent, os.W_OK)
            and android_pairing.digest(binary) == emulator):
        return Install("appimage", prefix, record["version"], revision, emulator)
    return Install("unknown", prefix)


@dataclass(frozen=True)
class Asset:
    url: str
    name: str
    size: int
    sha: str


@dataclass(frozen=True)
class Status:
    install: Install
    version: str
    url: str
    asset: Asset | None = None
    note: str = ""
    latest: bool = False     # nothing newer is out


def installer_asset(release, tag, version, machine):
    if machine != "x86_64":
        return None
    name = f"Bifrost-Installer-{version}-x86_64.AppImage"
    matches = [asset for asset in release["assets"] if isinstance(asset, dict) and asset.get("name") == name]
    if len(matches) != 1:
        return None
    asset = matches[0]
    url, size, digest = asset.get("browser_download_url"), asset.get("size"), asset.get("digest")
    if (url != f"{RELEASES}/download/{tag}/{name}" or asset.get("state") != "uploaded"
            or type(size) is not int or not 64 <= size <= MAX_INSTALLER
            or not isinstance(digest, str) or not re.fullmatch("sha256:" + SHA, digest)):
        return None
    return Asset(url, name, size, digest.split(":", 1)[1])


def select_release(install, releases, machine=None, installed=None):
    """The newest release for an install. `installed` is the version of one whose own record doesn't name it."""
    if not isinstance(releases, list) or len(releases) > 100:
        raise UpdateError("GitHub returned an invalid release list.")
    current = version_key(install.version)
    preview = current is not None and current[3] < 3
    candidates = {}
    for release in releases:
        if (not isinstance(release, dict) or type(release.get("draft")) is not bool
                or type(release.get("prerelease")) is not bool or not isinstance(release.get("assets"), list)
                or not isinstance(release.get("tag_name"), str)):
            raise UpdateError("GitHub returned incomplete release information.")
        tag = release["tag_name"]
        version = tag.removeprefix("v")
        key = version_key(version)
        if release["draft"] or not key:
            continue
        if not preview and (release["prerelease"] or key[3] < 3):
            continue
        if release.get("html_url") != f"{RELEASES}/tag/{tag}" or key in candidates:
            raise UpdateError("GitHub returned an unexpected release link or duplicate version.")
        candidates[key] = (release, tag, version)
    if not candidates:
        raise UpdateError("No published releases match this install's update channel.")
    newest = max(candidates)
    release, tag, version = candidates[newest]
    url = f"{RELEASES}/tag/{tag}"
    if install.kind != "appimage":
        current = version_key(installed)
        if current is None: return Status(install, version, url, note=f"Latest published stable release: {version}.")
        if newest > current: return Status(install, version, url, note=f"{version} is available. You have {installed}.")
    own = install.version or installed
    if newest == current:
        return Status(install, version, url, note=f"{own} is up to date.", latest=True)
    if newest < current:
        return Status(install, version, url, note=f"You have {own}; no newer release was found.", latest=True)
    asset = installer_asset(release, tag, version, machine or platform.machine())
    note = (f"{version} is available. You have {install.version}."
            if asset else f"{version} is available, but it doesn't have a verifiable installer for this machine.")
    return Status(install, version, url, asset, note)


def cdn_url(url):
    try:
        parts = urlsplit(url)
        return parts.scheme == "https" and parts.netloc in CDN and bool(parts.path) and not parts.fragment
    except ValueError:
        return False


class ReleaseRedirect(HTTPRedirectHandler):
    """API requests must stay fixed; release downloads may redirect only to GitHub's HTTPS asset storage."""
    def redirect_request(self, request, fp, code, msg, headers, newurl):
        if not request.full_url.startswith(RELEASES + "/download/") and not cdn_url(request.full_url):
            raise UpdateError("GitHub redirected the release check unexpectedly.")
        if not cdn_url(newurl):
            raise UpdateError("GitHub redirected the installer to an unexpected server.")
        return super().redirect_request(request, fp, code, msg, headers, newurl)


def open_url(url):
    api = url == API_RELEASES
    if not api and not re.fullmatch(re.escape(RELEASES) + r"/download/v?[0-9A-Za-z.-]+/Bifrost-Installer-[0-9A-Za-z.-]+-x86_64\.AppImage", url):
        raise UpdateError("The installer URL is not from the official releases.")
    headers = {"User-Agent": "Asgard-Update", "Accept": "application/vnd.github+json" if api else "application/octet-stream"}
    if api:
        headers["X-GitHub-Api-Version"] = "2022-11-28"
    return build_opener(ReleaseRedirect()).open(Request(url, headers=headers), timeout=15)


def check(root, fetch=open_url, cancel=None, installed=None):
    install = inspect_install(root)
    try:
        deadline = time.monotonic() + 20
        data = bytearray()
        with fetch(API_RELEASES) as response:
            while True:
                if cancel is not None and cancel.is_set():
                    raise Cancelled("Update check canceled.")
                chunk = response.read1(64 * 1024)
                if not chunk:
                    break
                data.extend(chunk)
                if len(data) > MAX_RELEASES or time.monotonic() > deadline:
                    raise UpdateError("The release check exceeded its size or time limit.")
        return select_release(install, json.loads(data), installed=installed)
    except (ValueError, OSError, HTTPException, UpdateError) as error:
        if isinstance(error, UpdateError):
            detail = str(error)
        elif isinstance(error, ValueError):
            detail = "GitHub returned unreadable release information."
        else:
            detail = "Couldn't reach GitHub to check for updates."
        if install.kind != "appimage":
            detail += "\n\n" + install.directions
        raise UpdateError(detail) from error


def newer(version, installed):
    """Is release `version` newer than the one installed? Not when either isn't a version."""
    release, own = version_key(version), version_key(installed)
    return release is not None and own is not None and release > own


def in_background(function):
    """Run `function` on a thread that doesn't keep the program open; its result is in the Future this returns."""
    future = Future()
    def job():
        try:
            future.set_result(function())
        except Exception as error:
            future.set_exception(error)
    threading.Thread(target=job, name="asgard-update-watch", daemon=True).start()
    return future


def stop_if_cancelled(cancel):
    if cancel.is_set():
        raise Cancelled("Download canceled. Nothing was installed.")


def discard(path):
    try:
        path.unlink(missing_ok=True)
        path.with_suffix(".log").unlink(missing_ok=True)
        path.parent.rmdir()
    except OSError:
        pass


def cache_directory():
    """Keep executables away from a redirected or shared XDG cache. Refuse writable ancestors under HOME."""
    home = Path.home().resolve()
    parent = home
    for name in (None, ".cache", "bifrost", "updates"):
        if name is not None:
            parent = parent / name
            parent.mkdir(mode=0o700, exist_ok=True)
        info = parent.lstat()
        if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.geteuid() or info.st_mode & 0o022:
            raise UpdateError("The installer cache isn't privately owned. Use the official release page instead.")
    return parent


def download(status, cancel, progress, root, fetch=open_url, cache=None):
    """Write a non-executable file in a private directory. Keep nothing on cancellation or verification failure."""
    asset = status.asset
    if asset is None or inspect_install(root) != status.install:
        raise UpdateError("This installation changed. Check for updates again.")
    stop_if_cancelled(cancel)
    directory = None
    path = None
    try:
        cache = Path(cache) if cache is not None else cache_directory()
        cache.mkdir(parents=True, exist_ok=True)
        directory = Path(tempfile.mkdtemp(prefix="asgard-update-", dir=cache))
        path = directory / asset.name
        received, sha = 0, hashlib.sha256()
        deadline = time.monotonic() + 20 * 60
        with fetch(asset.url) as response, path.open("xb") as output:
            while True:
                stop_if_cancelled(cancel)
                if time.monotonic() > deadline:
                    raise UpdateError("The installer download timed out.")
                chunk = response.read1(256 * 1024)
                if not chunk:
                    break
                received += len(chunk)
                if received > asset.size:
                    raise UpdateError("The installer download did not match the release.")
                sha.update(chunk)
                output.write(chunk)
                progress(received * 100 // asset.size)
        stop_if_cancelled(cancel)
        if received != asset.size or sha.hexdigest() != asset.sha:
            raise UpdateError("The installer failed its SHA-256 check. Nothing was installed.")
        return path
    except BaseException as error:
        if path is not None:
            discard(path)
        elif directory is not None:
            directory.rmdir()
        if isinstance(error, (OSError, HTTPException)):
            raise UpdateError("Couldn't download or save the installer.") from error
        raise


def open_installer(status, path, root, blocker, launch=subprocess.Popen):
    """A separate user choice, after download. Use the interactive installer, never --yes, sudo, a shell or Git."""
    if (not status.asset or path.name != status.asset.name or inspect_install(root) != status.install):
        raise UpdateError("This installation changed. Check for updates again.")
    try:
        if (not owned(path.parent) or path.parent.stat().st_mode & 0o077 or not owned(path)
                or not stat.S_ISREG(path.stat().st_mode) or path.stat().st_size != status.asset.size
                or android_pairing.digest(path) != status.asset.sha):
            raise UpdateError("The download changed or isn't in a private directory. Download it again.")
        # As close to opening as possible, after reading the downloaded file rather than before.
        if problem := blocker():
            raise UpdateError(problem)
        path.chmod(0o700)
        environment = {key: value for key, value in os.environ.items()
                       if key not in ("APPDIR", "APPIMAGE", "ARGV0", "OWD")}
        with path.with_suffix(".log").open("wb") as log:
            return launch([str(path), "--prefix", str(status.install.prefix)], env=environment,
                          stdout=log, stderr=subprocess.STDOUT, start_new_session=True, stdin=subprocess.DEVNULL)
    except OSError as error:
        raise UpdateError("Couldn't open the installer. The installation was not changed.") from error


def installer_result(status, path, root, code):
    installed = inspect_install(root)
    if code == 0 and installed.kind == "appimage" and installed.version == status.version:
        return True, f"{status.version} is installed. Close Asgard and reopen it to use the update."
    if code == 0 and installed == status.install:
        return False, "The installer closed without updating this copy."
    if code == 0:
        return False, "The installer closed, but Asgard couldn't confirm the update. Check your installation."
    try:
        with path.with_suffix(".log").open("rb") as stream:
            stream.seek(max(0, os.fstat(stream.fileno()).st_size - 4096))
            detail = stream.read(4096).decode(errors="replace")
    except OSError:
        detail = ""
    hint = (" This system may need FUSE support to open an AppImage." if "fuse" in detail.lower() else "")
    return False, f"The installer exited with code {code}.{hint} See Update instructions or the release page to try manually."
def dialog(parent, root, blocker, installing=lambda is_open: None, installed=None):
    """The launcher starts one bounded worker per choice; workers never touch Qt or open the installer. `installing` hears
    True once an installer is open, and False when it has closed without an update: only between the two can it replace files."""
    from android_gamepad import focus_ring
    from qt_binding.QtCore import QEvent, QTimer, Qt, QUrl
    from qt_binding.QtGui import QDesktopServices
    from qt_binding.QtWidgets import QDialog, QHBoxLayout, QLabel, QProgressBar, QPushButton, QVBoxLayout

    process = None
    restart = False
    class Updates(QDialog):
        def reject(self):
            if process is None:
                super().reject()

        def closeEvent(self, event):
            if process is None:
                super().closeEvent(event)
            else:
                event.ignore()

        def event(self, event):
            handled = super().event(event)
            if event.type() in (QEvent.Type.LayoutRequest, QEvent.Type.Resize):    # new text, a button shown, another width
                self.fit()
            return handled

        def fit(self):
            """Room for every button and the whole message: a layout does not grow a window for a wrapped label's new lines."""
            box = self.layout()
            if box is None:
                return
            self.setMinimumWidth(max(540, box.totalMinimumSize().width()))
            self.setMinimumHeight(box.totalHeightForWidth(self.width()))

    window = Updates(parent)
    window.setWindowTitle("Bifrost updates")
    focus_ring(window)
    layout = QVBoxLayout(window)
    message = QLabel(); message.setWordWrap(True)
    message.setTextFormat(Qt.TextFormat.PlainText); layout.addWidget(message)
    bar = QProgressBar(); bar.hide(); layout.addWidget(bar)
    buttons = QHBoxLayout(); layout.addLayout(buttons)
    releases = QPushButton("Release page…"); buttons.addWidget(releases)
    guide = QPushButton("Update instructions…"); buttons.addWidget(guide)
    buttons.addStretch()
    download_button = QPushButton("Download…"); buttons.addWidget(download_button); download_button.hide()
    run = QPushButton("Open installer…"); buttons.addWidget(run); run.hide()
    for button in (releases, guide, download_button, run):
        button.setAutoDefault(False)
    close = QPushButton("Close"); buttons.addWidget(close); close.setDefault(True); close.setFocus()
    current = None
    path = None
    task = None
    progress = 0
    cancel = threading.Event()

    def set_progress(value):
        nonlocal progress
        progress = value

    def work(kind, function):
        nonlocal task
        future = Future()
        task = (kind, future)
        bar.setRange(0, 100 if kind == "download" else 0); bar.setValue(0); bar.show()
        close.setText("Cancel")
        def job():
            if not UPDATE_WORKER.acquire(blocking=False):
                future.set_exception(UpdateError("A previous update request is finishing. Try again in a moment."))
                return
            try:
                with_worker = function()
            except Exception as error:
                UPDATE_WORKER.release()
                future.set_exception(error)
            else:
                UPDATE_WORKER.release()
                future.set_result(with_worker)
        threading.Thread(target=job, name="asgard-updates", daemon=True).start()

    def tick():
        nonlocal task, path, current, process, restart
        if process is not None:
            code = process.poll()
            if code is not None:
                process = None
                close.setEnabled(True)
                # A process ID does not tell us whether FUSE, the installer UI or installation succeeded.
                try:
                    restart, detail = installer_result(current, path, root, code)
                except Exception:
                    logging.getLogger(__name__).exception("could not confirm installer result")
                    detail = "The installer closed, but Asgard couldn't confirm the update. Check your installation."
                message.setText(detail)
                if restart:
                    close.setText("Close Asgard")
                else:
                    installing(False); run.show()
            return
        if task is None:
            return
        kind, result = task
        if kind == "download":
            bar.setValue(progress)
        if not result.done():
            return
        task = None; bar.hide(); close.setText("Close")
        try:
            value = result.result()
        except UpdateError as error:
            message.setText(str(error))
            download_button.setVisible(bool(current and current.asset))
            return
        except Exception:
            logging.getLogger(__name__).exception("update check or download failed")
            message.setText("Update check or download failed. Nothing was installed.")
            return
        if kind == "check":
            current = value
            prefix = f"\nInstallation: {current.install.prefix}." if current.install.prefix else ""
            if current.install.kind == "source" and current.install.revision:
                prefix += f" Build: {current.install.revision}."
            directions = "" if current.asset or current.latest else "\n\n" + current.install.directions
            message.setText(current.note + prefix + directions)
            download_button.setVisible(current.asset is not None)
        else:
            path = value
            message.setText(f"Downloaded and checked {current.version} against GitHub's SHA-256. "
                            f"It hasn't been installed. Open the installer to update {current.install.prefix}.")
            run.show()

    def start_download():
        if task is not None or current is None or current.asset is None:
            return
        download_button.hide()
        message.setText(f"Downloading the {current.version} installer ({current.asset.size / 1024**2:.0f} MiB)…")
        work("download", lambda: download(current, cancel, set_progress, root))

    def start_installer():
        nonlocal process
        if path is None or process is not None or restart:
            return
        try:
            process = open_installer(current, path, root, blocker)
        except UpdateError as error:
            message.setText(str(error))
            return
        installing(True); close.setEnabled(False); run.hide()
        message.setText("Waiting for the installer. Asgard won't start apps or setup while it is open. "
                        "Close the installer if you don't want to update.")

    releases.clicked.connect(lambda: QDesktopServices.openUrl(QUrl(current.url if current else RELEASES)))
    guide.clicked.connect(lambda: QDesktopServices.openUrl(QUrl(GUIDE)))
    download_button.clicked.connect(start_download); run.clicked.connect(start_installer); close.clicked.connect(window.reject)
    timer = QTimer(window); timer.timeout.connect(tick); timer.start(80)
    message.setText("Checking GitHub for a published release…")
    work("check", lambda: check(root, cancel=cancel, installed=installed))
    window.exec()
    timer.stop(); cancel.set()
    if task is not None and task[0] == "download":
        # The dialog can close after a download finishes but before tick takes ownership of the file.
        def cleanup(result):
            if result.exception() is None:
                discard(result.result())
        task[1].add_done_callback(cleanup)
    if path is not None and process is None:
        discard(path)  # also keeps the log until the installer process exits
    window.deleteLater()
    return restart
