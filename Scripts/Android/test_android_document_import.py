#!/usr/bin/env python3
"""An app gets private copies of the files its user picks in the desktop's file window, and nothing else.

These drive `DocumentImport`, its operations over the supervisor's socket and the window itself (offscreen, with
QT_QPA_PLATFORM=offscreen). The guest side is `ManagedServiceBatch`'s MANAGED_DESKTOP_FILES_OK."""
import json
import os
from pathlib import Path
import socket
import struct
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_document_import
from android_document_import import DocumentImport
from android_document_picker import QtOpenFiles, file_patterns, open_dialog
from android_processes import ProcessHost


class DocumentImportTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.copies = self.root / "copies"
        self.copies.mkdir()
        self.photo = self.root / "photo.png"
        self.photo.write_bytes(b"picture")
        self.chosen = [(str(self.photo), "image/png")]

    def service(self, chooser=None, **options):
        service = DocumentImport(chooser or (lambda *_: self.chosen), self.copies, allowed_pid=lambda pid: pid == 42,
                                 **{"attempt_interval": 0, **options})
        self.addCleanup(service.close)
        return service

    def pick(self, service, maximum=1):
        key = service.begin(42, ["image/*"], maximum)["request"]
        end = time.monotonic() + 5
        while (reply := service.poll(key)).get("pending") and time.monotonic() < end:
            time.sleep(.002)
        return key, reply

    def test_the_app_reads_a_copy_and_cannot_change_the_original(self):
        service = self.service()
        key, reply = self.pick(service)
        self.assertEqual(reply, {"files": 1})
        self.assertEqual(service.describe(key, 0), {"name": "photo.png", "size": 7, "mime": "image/png"})
        self.assertEqual(list(self.copies.iterdir()), [], "a copy has a name on the disk")
        first, second = service.open(key, 0), service.open(key, 0)
        self.assertEqual((os.read(first, 99), os.read(second, 99)), (b"picture", b"picture"))
        with self.assertRaises(OSError):
            os.write(first, b"x")
        with open(f"/proc/self/fd/{first}", "wb") as reopened:  # what a guest can do with any descriptor
            reopened.write(b"changed")
        os.close(first), os.close(second)
        self.assertEqual(self.photo.read_bytes(), b"picture")

    def test_only_chosen_regular_files_are_handed_over(self):
        os.mkfifo(self.root / "pipe")
        for path in (self.root / "pipe", self.root, self.root / "absent"):
            self.chosen = [(str(self.photo), "image/png"), (str(path), "image/png")]
            with self.subTest(path=path.name):
                key, reply = self.pick(self.service(), 2)
                self.assertEqual(reply["files"], 0)
                self.assertNotIn(str(self.root), reply["failure"], "a host path reached the app")
        self.chosen = [(str(self.photo), "image/png")] * 3
        self.assertEqual(self.pick(self.service(), 2)[1], {"files": 2})
        self.chosen = [(str(self.photo), "not a type")]
        service = self.service()
        self.assertEqual(service.describe(self.pick(service)[0], 0)["mime"], "application/octet-stream")

    def test_requests_are_checked(self):
        service = self.service()
        for types, maximum in ((["image"], 1), ([], 1), ("image/*", 1), (["image/*"], 0), (["image/*"], 101), (["image/*"], True)):
            with self.subTest(types=types, maximum=maximum), self.assertRaises(ValueError):
                service.begin(42, types, maximum)
        with self.assertRaises(PermissionError):
            service.begin(43, ["image/*"], 1)
        key, _ = self.pick(service)
        for index in (1, -1, None, True):
            with self.subTest(index=index), self.assertRaises(PermissionError):
                service.open(key, index)
        with self.assertRaises(PermissionError):
            service.poll("0" * 32)

    def test_one_window_at_a_time_and_an_abandoned_one_hands_over_nothing(self):
        closed = threading.Event()

        def chooser(_types, _maximum, cancelled):
            cancelled.wait(5)
            closed.set()
            return self.chosen

        service = self.service(chooser)
        key = service.begin(42, ["*/*"], 1)["request"]
        self.assertEqual(service.begin(42, ["*/*"], 1), {})
        service.abandon(key)
        self.assertTrue(closed.wait(5))
        with self.assertRaises(PermissionError):
            service.poll(key)

    def test_the_oldest_selections_go_first_and_closing_ends_all(self):
        with mock.patch.object(android_document_import, "KEPT_FILES", 2):
            service = self.service()
            keys = [self.pick(service)[0] for _ in range(3)]
            with self.assertRaises(PermissionError):
                service.describe(keys[0], 0)
            self.assertEqual(service.describe(keys[2], 0)["name"], "photo.png")
        service.close()
        with self.assertRaises(PermissionError):
            service.open(keys[2], 0)

    def test_the_supervisor_passes_the_file_over_its_socket(self):
        host = object.__new__(ProcessHost)  # without the emulator its constructor starts
        host.token, host.document_import = "private test socket only", self.service()
        host.document_import.allowed_pid = lambda pid: pid == os.getpid()

        def request(operation, **values):
            client, server = socket.socketpair()
            with client, server:
                data = json.dumps({"operation": operation, "token": host.token, **values}).encode()
                client.sendall(struct.pack("!I", len(data)) + data)
                host.serve(server)
                packet, descriptors, _, _ = socket.recv_fds(client, 8192, 2)
                return json.loads(packet[4:]), descriptors

        key = request("import_begin", types=["image/*"], maximum=1)[0]["request"]
        while request("import_poll", id=key)[0].get("pending"):
            time.sleep(.002)
        self.assertEqual(request("import_describe", id=key, index=0)[0]["name"], "photo.png")
        reply, descriptors = request("import_open", id=key, index=0)
        self.assertEqual((reply, len(descriptors)), ({}, 1))
        with os.fdopen(descriptors[0], "rb") as file:
            self.assertEqual(file.read(), b"picture")
        self.assertIn("error", request("import_open", id=key, index=1)[0])
        host.document_import = None
        self.assertEqual(request("import_begin", types=["image/*"], maximum=1)[0], {"error": "Picking files is unavailable"})


@unittest.skipUnless(os.environ.get("QT_QPA_PLATFORM") == "offscreen", "explicit offscreen test only")
class FileWindowTests(unittest.TestCase):
    def test_the_window_offers_the_types_the_app_takes(self):
        from qt_binding.QtCore import QMimeDatabase
        from qt_binding.QtWidgets import QApplication, QFileDialog
        app = QApplication.instance() or QApplication(["asgard-offscreen-test"])
        database = QMimeDatabase()
        self.assertEqual(file_patterns(["*/*", "image/png"], database), [])
        pictures = file_patterns(["image/*"], database)
        self.assertTrue({"*.png", "*.jpg", "*.webp"} <= set(pictures) and "*.mp4" not in pictures, pictures)
        self.assertEqual(file_patterns(["application/pdf"], database), ["*.pdf"])
        for many, mode in ((False, QFileDialog.FileMode.ExistingFile), (True, QFileDialog.FileMode.ExistingFiles)):
            dialog = open_dialog(QFileDialog, "Firefox", pictures, many, directory="/")
            self.assertEqual(dialog.fileMode(), mode)
            self.assertIn("Firefox", dialog.windowTitle())
            self.assertEqual(len(dialog.nameFilters()), 2)

    def test_the_window_runs_in_its_own_process_and_cancel_chooses_nothing(self):
        cancelled = threading.Event()
        threading.Timer(1, cancelled.set).start()
        started = time.monotonic()
        self.assertEqual(QtOpenFiles("Firefox")(["image/*"], 1, cancelled), [])
        self.assertGreater(time.monotonic() - started, .9, "the window's process ended by itself")


if __name__ == "__main__":
    unittest.main()
