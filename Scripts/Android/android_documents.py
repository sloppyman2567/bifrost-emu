"""One explicitly selected, write-only Linux export at a time in an Android app session."""
from dataclasses import dataclass, field
import os
from pathlib import Path
import re
import secrets
import select
import threading
import time
import unicodedata

MAX_EXPORT = 8 * 1024 * 1024
SESSION_SECONDS = 30
MIME = re.compile(r"[A-Za-z0-9!#$&^_.+-]+/[A-Za-z0-9!#$&^_.+-]+", re.ASCII)


def suggested_name(name):
    if not isinstance(name, str) or not name.strip() or name != name.strip() or name.startswith("."):
        return "document"
    if any(unicodedata.category(c).startswith("C") or c in "/\\" for c in name) or len(name.encode("utf-8")) > 120:
        return "document"
    return name


@dataclass
class Grant:
    pid: int
    key: str
    directory: int
    name: str
    deadline: float
    cancel: threading.Event = field(default_factory=threading.Event)
    done: threading.Event = field(default_factory=threading.Event)
    used: bool = False
    data: bytearray | None = None


class DocumentExport:
    """Accept paths only from the injected host chooser. Guest requests carry a title or an opaque ID."""

    def __init__(self, chooser, clock=time.monotonic):
        self.chooser, self.clock = chooser, clock
        self.lock = threading.Lock()
        self.grant = None
        self.closed = False

    def _clear(self):
        grant, self.grant = self.grant, None
        if grant:
            grant.cancel.set()
            os.close(grant.directory)

    def close(self):
        with self.lock:
            self.closed = True
            self._clear()

    def select(self, pid, name, mime):
        name = suggested_name(name)
        if not isinstance(mime, str) or len(mime) > 120 or not MIME.fullmatch(mime):
            mime = "application/octet-stream"
        with self.lock:
            if self.closed:
                raise PermissionError("Document export session ended")
            if self.grant and self.grant.deadline <= self.clock():
                self._clear()
            if self.grant:
                raise PermissionError("One document export at a time")
        selected = self.chooser(name, mime)
        return self._apply_destination(pid, selected)

    def _apply_destination(self, pid, selected):
        if selected is None:
            return {}
        path = Path(selected)
        if not path.is_absolute() or not path.name or path.name in (".", ".."):
            raise ValueError("No local destination was selected")
        try:
            directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
        except OSError:
            raise OSError("Cannot open the selected destination directory") from None
        try:
            try:
                os.stat(path.name, dir_fd=directory, follow_symlinks=False)
            except FileNotFoundError:
                pass
            else:
                return {}
            with self.lock:
                if self.closed or self.grant:
                    return {}
                self.grant = Grant(pid, secrets.token_hex(16), directory, path.name, self.clock() + SESSION_SECONDS)
                directory = None
                return dict(id=self.grant.key)
        except OSError:
            raise OSError("Cannot check the selected destination") from None
        finally:
            if directory is not None:
                os.close(directory)

    def _owned(self, pid, key):
        if self.grant and self.grant.deadline <= self.clock():
            self._clear()
        grant = self.grant
        if not grant or grant.pid != pid or not isinstance(key, str) or not secrets.compare_digest(grant.key, key):
            raise PermissionError("This document grant is not available")
        return grant

    def start(self, pid, key):
        with self.lock:
            grant = self._owned(pid, key)
            if grant.used:
                raise PermissionError("This document grant has already been opened")
            read_fd, write_fd = os.pipe2(os.O_CLOEXEC)
            try:
                threading.Thread(target=self._collect, args=(grant, read_fd), daemon=True).start()
            except BaseException:
                os.close(read_fd)
                os.close(write_fd)
                raise
            grant.used = True
            return write_fd

    def _collect(self, grant, fd):
        data = bytearray()
        try:
            while self.clock() < grant.deadline and not grant.cancel.is_set():
                if not select.select([fd], [], [], 0.1)[0]:
                    continue
                chunk = os.read(fd, min(65536, MAX_EXPORT - len(data) + 1))
                if not chunk:
                    grant.data = data
                    return
                data.extend(chunk)
                if len(data) > MAX_EXPORT:
                    return
        finally:
            os.close(fd)
            grant.done.set()

    def cancel(self, pid, key):
        with self.lock:
            self._owned(pid, key)
            self._clear()

    def finish(self, pid, key):
        with self.lock:
            grant = self._owned(pid, key)
            if not grant.used:
                raise PermissionError("This document was not opened")
        if not grant.done.wait(3):
            self.cancel(pid, key)
            raise OSError("The document stream is still open")
        with self.lock:
            self._owned(pid, key)
            try:
                if grant.data is None:
                    raise OSError("Incomplete, canceled, or oversized document")
                self._publish(grant)
            finally:
                self._clear()

    @staticmethod
    def _publish(grant):
        # Create a temporary file beside the chosen destination; link it in atomically without replacing anything.
        stage = ".bifrost-export-" + secrets.token_hex(16)
        try:
            fd = os.open(stage, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                         0o600, dir_fd=grant.directory)
            try:
                with os.fdopen(fd, "wb") as output:
                    output.write(grant.data)
                    output.flush()
                    os.fsync(output.fileno())
                os.link(stage, grant.name, src_dir_fd=grant.directory, dst_dir_fd=grant.directory,
                        follow_symlinks=False)
            finally:
                os.unlink(stage, dir_fd=grant.directory)
        except OSError:
            raise OSError("Cannot create the selected file; nothing was replaced") from None

@dataclass
class Selection:
    pid: int
    key: str
    deadline: float
    cancelled: threading.Event = field(default_factory=threading.Event)
    resolved: bool = False
    destination: tuple | None = None


@dataclass
class Publication:
    grant: Grant
    directory: int
    status: str = "staging"
    worker_done: bool = False


class AsyncDocumentExport(DocumentExport):
    """One pending, cancellable desktop dialog. Its result arrives through a new supervisor request."""

    def __init__(self, chooser, *, allowed_pid, picker_seconds=120, attempt_interval=2.0, clock=time.monotonic):
        super().__init__(chooser, clock=clock)
        self.allowed_pid = allowed_pid
        self.picker_seconds = picker_seconds
        self.attempt_interval = attempt_interval
        self.last_attempt = -float("inf")
        self.pending = None
        self.selection_worker = None
        self.publication = None

    def _eligible(self, pid):
        if self.closed or not self.allowed_pid(pid):
            raise PermissionError("Only this app's running main session can export a document")

    def _clear_pending(self):
        pending, self.pending = self.pending, None
        if pending is not None:
            pending.cancelled.set()
            if pending.destination is not None:
                os.close(pending.destination[0])

    def close(self):
        with self.lock:
            self.closed = True
            self._clear_pending()
            if self.publication is not None and self.publication.status == "staging":
                self.publication.status = "canceled"
            self._clear()

    def begin(self, pid, name, mime):
        name = suggested_name(name)
        if not isinstance(mime, str) or len(mime) > 120 or not MIME.fullmatch(mime):
            mime = "application/octet-stream"
        with self.lock:
            self._eligible(pid)
            now = self.clock()
            if self.grant and self.grant.deadline <= now:
                self._clear()
            if self.pending and self.pending.deadline <= now:
                self._clear_pending()
            if self.publication is not None:
                if not self.publication.worker_done:
                    return {}
                if self.publication.status != "canceled" and now < self.publication.grant.deadline:
                    return {}
                self.publication = None
            if self.grant or self.pending or self.selection_worker is not None or now - self.last_attempt < self.attempt_interval:
                return {}
            self.last_attempt = now
            job = Selection(pid, secrets.token_hex(16), now + self.picker_seconds)
            self.pending = self.selection_worker = job
            try:
                threading.Thread(target=self._choose, args=(job, name, mime), name="AsgardSavePicker", daemon=True).start()
            except BaseException:
                self.pending = self.selection_worker = None
                raise
            return dict(request=job.key)

    def _choose(self, job, name, mime):
        # A human may take minutes; never wait for the picker or the destination filesystem in ProcessHost.serve().
        path = None
        directory = None
        try:
            selected = self.chooser(name, mime, job.cancelled)
            if selected is not None and not job.cancelled.is_set():
                path = Path(selected)
            if path and path.is_absolute() and path.name and ".." not in path.parts:
                directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC)
                try:
                    os.stat(path.name, dir_fd=directory, follow_symlinks=False)
                except FileNotFoundError:
                    with self.lock:
                        if self.pending is job and not self.closed and self.allowed_pid(job.pid):
                            job.destination = (directory, path.name)
                            directory = None
        except (OSError, ValueError, TypeError):
            pass   # Do not disclose host paths/errors to the guest.
        finally:
            if directory is not None:
                os.close(directory)
            with self.lock:
                job.resolved = True
                self.selection_worker = None

    def _job(self, pid, key):
        self._eligible(pid)
        job = self.pending
        if job is None or job.pid != pid or not isinstance(key, str) or not secrets.compare_digest(job.key, key):
            raise PermissionError("This selection is no longer available")
        return job

    def poll(self, pid, key):
        with self.lock:
            job = self._job(pid, key)
            if self.clock() < job.deadline and not job.resolved:
                return dict(pending=True)
            if self.clock() < job.deadline and job.destination is not None:
                directory, name = job.destination
                job.destination = None
                self.grant = Grant(pid, secrets.token_hex(16), directory, name, self.clock() + SESSION_SECONDS)
            self._clear_pending()
            return dict(id=self.grant.key) if self.grant else {}

    def cancel_selection(self, pid, key):
        with self.lock:
            self._job(pid, key)
            self._clear_pending()

    def _owned(self, pid, key):
        self._eligible(pid)
        return super()._owned(pid, key)

    def cancel(self, pid, key):
        with self.lock:
            grant = self._owned(pid, key)
            job = self.publication
            if job is not None and job.grant is grant:
                if job.status == "finalizing":
                    raise RuntimeError("This document is already finishing on Linux")
                if job.status == "staging":
                    job.status = "canceled"
            self._clear()

    def submit_commit(self, pid, key):
        with self.lock:
            grant = self._owned(pid, key)
            if not grant.used or self.publication is not None:
                raise PermissionError("No new document is ready to save")
            job = Publication(grant, os.dup(grant.directory))
            self.publication = job
            try:
                threading.Thread(target=self._write, args=(job,), name="AsgardDocumentWriter", daemon=True).start()
            except BaseException:
                self.publication = None
                os.close(job.directory)
                raise
            return dict(status=job.status)

    def _publication(self, pid, key):
        self._eligible(pid)
        job = self.publication
        if (job is None or job.grant.pid != pid or not isinstance(key, str)
                or not secrets.compare_digest(job.grant.key, key)):
            raise PermissionError("No such pending document")
        return job

    def poll_commit(self, pid, key):
        with self.lock:
            job = self._publication(pid, key)
            status = job.status
            if job.worker_done:
                self.publication = None
            return dict(status=status)

    def cancel_commit(self, pid, key):
        with self.lock:
            job = self._publication(pid, key)
            if job.status == "staging":
                job.status = "canceled"
                self._clear()
            return dict(status=job.status)

    @staticmethod
    def _stage(directory, data):
        # If the chosen filesystem does not implement unnamed staging, fail closed. It must not leave
        # a partly written file (or named temporary file) when canceled or the supervisor exits.
        fd = os.open(".", os.O_TMPFILE | os.O_WRONLY | os.O_CLOEXEC, 0o600, dir_fd=directory)
        try:
            with os.fdopen(os.dup(fd), "wb") as output:
                output.write(data)
                output.flush()
                os.fsync(output.fileno())
        except BaseException:
            os.close(fd)
            raise
        return fd

    @staticmethod
    def _make_visible(fd, directory, name):
        # linkat follows this procfd to the same unnamed inode on the selected filesystem. An existing
        # destination, including a dangling symlink, makes this fail rather than replacing it.
        os.link(f"/proc/self/fd/{fd}", name, dst_dir_fd=directory, follow_symlinks=True)

    def _write(self, job):
        fd = None
        status = "failed"
        grant = job.grant
        try:
            if not grant.done.wait(3) or grant.data is None:
                return
            with self.lock:
                if (job.status != "staging" or self.grant is not grant
                        or self.closed or not self.allowed_pid(grant.pid)):
                    status = "canceled"
                    return
            fd = self._stage(job.directory, grant.data)
            with self.lock:
                if (job.status != "staging" or self.grant is not grant or self.closed
                        or not self.allowed_pid(grant.pid) or self.clock() >= grant.deadline):
                    status = "canceled"
                    return
                # The no-replace syscall is now committed for execution. We cannot promise to cancel it
                # even if a remote/degraded filesystem blocks in the kernel. No I/O holds the lock.
                job.status = "finalizing"
            self._make_visible(fd, job.directory, grant.name)
            status = "saved"
        except (OSError, ValueError):
            pass  # Never send a host pathname or filesystem error detail to the app.
        finally:
            for descriptor in (fd, job.directory):
                if descriptor is not None:
                    try:
                        os.close(descriptor)
                    except OSError:
                        pass
            with self.lock:
                if job.status != "canceled":
                    job.status = status
                job.worker_done = True
                if self.grant is grant:
                    self._clear()
