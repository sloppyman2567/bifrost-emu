"""The desktop file windows an app's request opens, in a process of their own: a single, new, local filename to save under
(it never opens the destination), or existing files to hand to the app."""
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from android_notify import clean

MAX_REPLY = 16_384
MAX_OPEN_REPLY = 1 << 20
PICK_SECONDS = 120
OPEN_SECONDS = 1800
HELPER = Path(__file__).resolve()


def local_path(value):
    if not isinstance(value, str) or "\x00" in value or len(value) > 4096:
        return None
    path = Path(value)
    return path if path.is_absolute() and path.name and ".." not in path.parts else None


class QtFileWindow:
    def __init__(self, app, *, environment=None, popen=subprocess.Popen, timeout):
        self.app = clean(app, 120) or "Android app"
        self.environment = dict(os.environ if environment is None else environment)
        self.popen, self.timeout = popen, timeout

    def ask(self, query, cancelled, max_reply):
        """The helper's answer to `query`, or None when it was cancelled, failed or took too long."""
        if cancelled.is_set():
            return None
        try:
            with self.popen([sys.executable, "-B", str(HELPER), str(os.getpid())],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, env=self.environment, start_new_session=True) as picker:
                try:
                    query = json.dumps(query).encode()
                    deadline = time.monotonic() + self.timeout
                    while not cancelled.is_set() and time.monotonic() < deadline:
                        try:
                            reply, _ = picker.communicate(query, timeout=.1)
                        except subprocess.TimeoutExpired:
                            query = None  # communicate() sends the first payload only.
                            continue
                        if cancelled.is_set() or picker.returncode or len(reply) > max_reply:
                            return None
                        return json.loads(reply)
                    return None
                finally:
                    if picker.poll() is None:
                        picker.terminate()
                        try:
                            picker.wait(timeout=.5)
                        except subprocess.TimeoutExpired:
                            picker.kill()
        except (OSError, ValueError):
            return None


class QtSaveFile(QtFileWindow):
    def __init__(self, package, *, timeout=PICK_SECONDS, **options):
        super().__init__(package, timeout=timeout, **options)

    def __call__(self, name, _mime, cancelled):
        from android_documents import suggested_name
        return local_path(self.ask({"name": suggested_name(name), "package": self.app}, cancelled, MAX_REPLY))


class QtOpenFiles(QtFileWindow):
    def __init__(self, app, *, timeout=OPEN_SECONDS, **options):
        super().__init__(app, timeout=timeout, **options)

    def __call__(self, types, maximum, cancelled):
        """[path, MIME type] of each existing file the user chose for the app."""
        reply = self.ask({"types": types, "maximum": maximum, "app": self.app}, cancelled, MAX_OPEN_REPLY)
        return [(path, mime) for path, mime in reply or () if local_path(path)]


def save_dialog(QFileDialog, QMessageBox, package, name, directory=None):
    class SaveNew(QFileDialog):
        def accept(self):
            selected = self.selectedFiles()
            path = local_path(selected[0]) if len(selected) == 1 else None
            if path is None:
                return
            if path.is_dir():
                super().accept()  # enter directory; do not complete the save
                return
            if os.path.lexists(path):
                QMessageBox.warning(self, "Choose a new filename",
                                    "That name already exists. Choose a different name.")
                return
            super().accept()

    dialog = SaveNew()
    dialog.setOption(QFileDialog.Option.DontUseNativeDialog)
    dialog.setOption(QFileDialog.Option.ReadOnly)  # this dialog is not a host file manager
    dialog.setOption(QFileDialog.Option.DontConfirmOverwrite)  # checked above, never offers replacement
    dialog.setFileMode(QFileDialog.FileMode.AnyFile)
    dialog.setAcceptMode(QFileDialog.AcceptMode.AcceptSave)
    if directory is not None:
        dialog.setDirectory(str(directory))
    dialog.setWindowTitle("Asgard • Save a new file from " + package)
    dialog.selectFile(name)
    return dialog


def file_patterns(types, database):
    """The filename patterns ("*.png") of the MIME types an app asked for ("image/*"); none for "any file"."""
    if "*/*" in types:
        return []
    exact, groups = set(types), {mime[:-1] for mime in types if mime.endswith("/*")}
    return sorted({pattern for mime in database.allMimeTypes() for pattern in mime.globPatterns()
                   if mime.name() in exact or exact.intersection(mime.aliases()) or mime.name().split("/")[0] + "/" in groups})


def open_dialog(QFileDialog, app, patterns, many, directory=None):
    dialog = QFileDialog()
    dialog.setOption(QFileDialog.Option.ReadOnly)  # this dialog is not a host file manager
    dialog.setAcceptMode(QFileDialog.AcceptMode.AcceptOpen)
    dialog.setFileMode(QFileDialog.FileMode.ExistingFiles if many else QFileDialog.FileMode.ExistingFile)
    if patterns:
        dialog.setNameFilters([f"Supported files ({' '.join(patterns)})", "All files (*)"])
    if directory is not None:
        dialog.setDirectory(str(directory))
    dialog.setWindowTitle(("Choose files for " if many else "Choose a file for ") + app)
    return dialog


def choose_files(request, parent):
    from qt_binding.QtWidgets import QApplication, QFileDialog, QMessageBox
    from qt_binding.QtCore import QMimeDatabase, QStandardPaths
    app, database = QApplication(["Asgard File Picker"]), QMimeDatabase()
    types, maximum = request["types"], request["maximum"]
    pictures = all(mime.startswith(("image/", "video/")) for mime in types)
    location = QStandardPaths.StandardLocation.PicturesLocation if pictures else QStandardPaths.StandardLocation.HomeLocation
    directory = QStandardPaths.writableLocation(location)
    dialog = open_dialog(QFileDialog, clean(request["app"], 120) or "Android app", file_patterns(types, database), maximum > 1,
                         directory if directory and Path(directory).is_dir() else Path.home())
    end_with(dialog, parent, OPEN_SECONDS)
    while os.getppid() == parent and dialog.exec():
        selected = dialog.selectedFiles()
        if len(selected) <= maximum:
            return [[path, database.mimeTypeForFile(path).name()] for path in selected]
        QMessageBox.warning(dialog, "Too many files", f"Choose at most {maximum} files.")
    return []


def end_with(dialog, parent, seconds):
    """A killed supervisor also closes its picker. It cannot depend on its worker thread getting to run cleanup."""
    from qt_binding.QtCore import QTimer
    parent_check = QTimer(dialog)
    parent_check.timeout.connect(lambda: dialog.reject() if os.getppid() != parent else None)
    parent_check.start(200)
    QTimer.singleShot(seconds * 1000, dialog.reject)


def main(parent):
    from android_documents import suggested_name
    if os.getppid() != parent:
        return None
    # This subprocess's stdin belongs to the supervisor, never an Android app.
    request = json.loads(sys.stdin.buffer.read(16385))
    if isinstance(request, dict) and sorted(request) == ["app", "maximum", "types"]:
        return choose_files(request, parent)
    if not isinstance(request, dict) or sorted(request) != ["name", "package"]:
        raise ValueError("Invalid desktop picker input")
    from qt_binding.QtWidgets import QApplication, QFileDialog, QMessageBox
    from qt_binding.QtCore import QStandardPaths
    app = QApplication(["Asgard File Export"])
    directory = QStandardPaths.writableLocation(QStandardPaths.StandardLocation.DocumentsLocation)
    if not directory or not Path(directory).is_dir():
        directory = Path.home()
    dialog = save_dialog(QFileDialog, QMessageBox, clean(request["package"], 120) or "Android app",
                         suggested_name(request["name"]), directory=directory)
    end_with(dialog, parent, PICK_SECONDS)
    if os.getppid() != parent or not dialog.exec():
        return None
    selected = dialog.selectedFiles()
    path = local_path(selected[0]) if len(selected) == 1 else None
    return None if path is None else str(path)


if __name__ == "__main__":
    result = main(int(sys.argv[1]))
    print(json.dumps(result), flush=True)
