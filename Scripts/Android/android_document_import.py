"""Host files the user hands to a running app: Android's photo and file pickers, answered by a desktop file window.

An app gets the name, size and type of each file the user chose and a private copy to read, never a host path and never
the file itself: a guest can reopen a read-only descriptor for writing. The copies are unnamed files, so they are gone
when the session ends."""
from collections import OrderedDict
from dataclasses import dataclass, field
import os
from pathlib import Path
import re
import secrets
import stat
import tempfile
import threading
import time

from android_processes import copy_file

MIME = re.compile(r'[A-Za-z0-9*][A-Za-z0-9!#$&^_.+*-]{0,59}/[A-Za-z0-9*][A-Za-z0-9!#$&^_.+*-]{0,59}\Z')
MAX_TYPES = 50
MAX_FILES = 100         # one selection: Android 15's MediaStore.getPickImagesMaxLimit()
KEPT_FILES = 300        # all selections of a session; the oldest go first
MAX_FILE = 16 << 30


@dataclass
class Selection:
    pid: int
    cancelled: threading.Event = field(default_factory=threading.Event)
    files: list = None  # (name, size, mime, open copy) of each file, once the window has closed
    failure: str = None

    def close(self):
        self.cancelled.set()
        for *_, copy in self.files or ():
            copy.close()


class DocumentImport:
    """One file window at a time, on a worker thread: the user may take minutes, and the supervisor must keep answering."""

    def __init__(self, chooser, directory, *, allowed_pid, attempt_interval=1.0, clock=time.monotonic):
        self.chooser, self.directory, self.allowed_pid = chooser, Path(directory), allowed_pid
        self.attempt_interval, self.clock = attempt_interval, clock
        self.last_attempt = -float('inf')
        self.lock = threading.Lock()
        self.selections = OrderedDict()
        self.choosing = self.closed = False

    def close(self):
        with self.lock:
            self.closed = True
            for selection in self.selections.values():
                selection.close()
            self.selections.clear()

    def begin(self, pid, types, maximum):
        """Open the window. Answers its selection's key, or nothing while another one is open."""
        if (not isinstance(types, list) or not 0 < len(types) <= MAX_TYPES
                or not all(isinstance(mime, str) and MIME.match(mime) for mime in types)):
            raise ValueError('Invalid file types')
        if type(maximum) is not int or not 0 < maximum <= MAX_FILES:
            raise ValueError('Invalid file count')
        with self.lock:
            if self.closed or not self.allowed_pid(pid):
                raise PermissionError("Only this app's running main session can ask for files")
            now = self.clock()
            if self.choosing or now - self.last_attempt < self.attempt_interval:
                return {}
            self.last_attempt = now
            key, selection = secrets.token_hex(16), Selection(pid)
            threading.Thread(target=self._choose, args=(selection, types, maximum), name='AsgardFilePicker', daemon=True).start()
            self.choosing, self.selections[key] = True, selection
            return dict(request=key)

    def _choose(self, selection, types, maximum):
        files, failure = [], None
        try:
            for path, mime in self.chooser(types, maximum, selection.cancelled)[:maximum]:
                if selection.cancelled.is_set():
                    break
                files.append(self._copy(path, mime))
        except (OSError, TypeError, ValueError) as error:
            failure = getattr(error, 'strerror', None) or str(error)  # without the host path
        with self.lock:
            self.choosing = False
            if failure or selection.cancelled.is_set():
                for *_, copy in files:
                    copy.close()
                files = []
            selection.files, selection.failure = files, failure
            while sum(len(kept.files or ()) for kept in self.selections.values()) > KEPT_FILES:
                self.selections.popitem(last=False)[1].close()

    def _copy(self, path, mime):
        path = Path(path)
        with os.fdopen(os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_CLOEXEC), 'rb') as source:
            if not stat.S_ISREG(os.fstat(source.fileno()).st_mode):
                raise ValueError('Not a regular file')
            copy = tempfile.TemporaryFile(dir=self.directory)
            try:
                copy_file(source, copy, MAX_FILE)
                copy.flush()
            except BaseException:
                copy.close()
                raise
        name = path.name.encode('utf-8', 'replace').decode()
        return (name, os.fstat(copy.fileno()).st_size,
                mime if isinstance(mime, str) and MIME.match(mime) else 'application/octet-stream', copy)

    def _selection(self, key):
        selection = self.selections.get(key) if isinstance(key, str) else None
        if selection is None:
            raise PermissionError('This selection is no longer available')
        return selection

    def _file(self, key, index):
        files = self._selection(key).files or ()
        if type(index) is not int or not 0 <= index < len(files):
            raise PermissionError('This file is no longer available')
        return files[index]

    def poll(self, key):
        """The number of files chosen (0 after Cancel), once the window has closed and they are copied."""
        with self.lock:
            selection = self._selection(key)
            if selection.files is None:
                return dict(pending=True)
            return dict(files=len(selection.files), **({'failure': selection.failure} if selection.failure else {}))

    def describe(self, key, index):
        with self.lock:
            name, size, mime, _ = self._file(key, index)
            return dict(name=name, size=size, mime=mime)

    def open(self, key, index):
        """A read-only descriptor of the copy with its own position."""
        with self.lock:
            return os.open(f'/proc/self/fd/{self._file(key, index)[3].fileno()}', os.O_RDONLY | os.O_CLOEXEC)

    def abandon(self, key):
        with self.lock:
            self._selection(key)
            self.selections.pop(key).close()
