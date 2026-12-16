"""Scratch host picker: choose a single, new, local filename. It never opens the destination."""
import json
import os
from pathlib import Path
import subprocess
import sys
import time

from android_notify import clean

MAX_REPLY = 16_384
PICK_SECONDS = 120
HELPER = Path(__file__).resolve()


def local_path(value):
    if not isinstance(value, str) or "\x00" in value or len(value) > 4096:
        return None
    path = Path(value)
    return path if path.is_absolute() and path.name and ".." not in path.parts else None


class QtSaveFile:
    def __init__(self, package, *, environment=None, popen=subprocess.Popen, timeout=PICK_SECONDS):
        self.package = clean(package, 120) or "Android app"
        self.environment = dict(os.environ if environment is None else environment)
        self.popen, self.timeout = popen, timeout

    def __call__(self, name, _mime, cancelled):
        from android_documents import suggested_name
        if cancelled.is_set():
            return None
        try:
            with self.popen([sys.executable, "-B", str(HELPER), str(os.getpid())],
                            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.DEVNULL, env=self.environment, start_new_session=True) as picker:
                try:
                    query = json.dumps({"name": suggested_name(name), "package": self.package}).encode()
                    deadline = time.monotonic() + self.timeout
                    while not cancelled.is_set() and time.monotonic() < deadline:
                        try:
                            reply, _ = picker.communicate(query, timeout=.1)
                        except subprocess.TimeoutExpired:
                            query = None  # communicate() sends the first payload only.
                            continue
                        if cancelled.is_set() or picker.returncode or len(reply) > MAX_REPLY:
                            return None
                        return local_path(json.loads(reply))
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


def main(parent):
    from android_documents import suggested_name
    if os.getppid() != parent:
        return None
    # This subprocess's stdin belongs to the supervisor, never an Android app.
    request = json.loads(sys.stdin.buffer.read(16385))
    if not isinstance(request, dict) or sorted(request) != ["name", "package"]:
        raise ValueError("Invalid desktop picker input")
    from qt_binding.QtWidgets import QApplication, QFileDialog, QMessageBox
    from qt_binding.QtCore import QStandardPaths, QTimer
    app = QApplication(["Asgard File Export"])
    directory = QStandardPaths.writableLocation(QStandardPaths.StandardLocation.DocumentsLocation)
    if not directory or not Path(directory).is_dir():
        directory = Path.home()
    dialog = save_dialog(QFileDialog, QMessageBox, clean(request["package"], 120) or "Android app",
                         suggested_name(request["name"]), directory=directory)
    # A killed supervisor also closes its picker. It cannot depend on its worker thread getting to run cleanup.
    parent_check = QTimer(dialog)
    parent_check.timeout.connect(lambda: dialog.reject() if os.getppid() != parent else None)
    parent_check.start(200)
    QTimer.singleShot(PICK_SECONDS * 1000, dialog.reject)
    if os.getppid() != parent or not dialog.exec():
        return None
    selected = dialog.selectedFiles()
    return local_path(selected[0]) if len(selected) == 1 else None


if __name__ == "__main__":
    result = main(int(sys.argv[1]))
    print(json.dumps(str(result) if result is not None else None), flush=True)
