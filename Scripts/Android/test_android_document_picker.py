"""No desktop dialog: subprocess contract, cancellable supervisor and offscreen widget tests."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock

from android_document_picker import HELPER, QtSaveFile, local_path, save_dialog
from android_documents import AsyncDocumentExport
from android_managed import managed_document_export


class PickerTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name)
        self.path = self.root / "chosen.dat"
        self.cancelled = threading.Event()

    def callback(self, handler):
        self.arguments = None

        def start(argv, **kw):
            self.arguments = argv, kw.copy()
            return subprocess.Popen([sys.executable, "-c", handler], **kw)

        return start

    def test_helper_argv_host_only_payload_and_local_path(self):
        expected = {"name": "document", "package": "org.bifrost.fixture"}
        handler = f"""import json, sys
assert json.load(sys.stdin) == {expected!r}
print(json.dumps({str(self.path)!r}))"""
        picker = QtSaveFile("org.bifrost.fixture", popen=self.callback(handler),
                            environment={"HOST_ONLY": "1"})
        self.assertEqual(picker("../guest supplied.dat", "text/html", self.cancelled), self.path)
        argv, kwargs = self.arguments
        self.assertEqual(argv, [sys.executable, "-B", str(HELPER), str(os.getpid())])
        self.assertEqual(kwargs["env"], {"HOST_ONLY": "1"})
        self.assertFalse(self.path.exists())

    def test_helper_failures_timeout_and_cancellation(self):
        for handler in ('print("not json")', 'print(\'"network://a/b"\')', 'print("null")', 'raise SystemExit(1)'):
            picker = QtSaveFile("pkg", popen=self.callback(handler), environment={})
            self.assertIsNone(picker("name", "text/plain", self.cancelled))

        process = None
        def start(*_a, **kw):
            nonlocal process
            process = subprocess.Popen([sys.executable, "-c", "import time;time.sleep(60)"], **kw)
            return process

        picker = QtSaveFile("pkg", popen=start, environment={}, timeout=.12)
        t = time.monotonic()
        self.assertIsNone(picker("name", "text/plain", self.cancelled))
        self.assertLess(time.monotonic() - t, 2)
        self.assertIsNotNone(process.poll())

        picker = QtSaveFile("pkg", popen=start, environment={}, timeout=15)
        threading.Timer(.12, self.cancelled.set).start()
        t = time.monotonic()
        self.assertIsNone(picker("name", "text/plain", self.cancelled))
        self.assertLess(time.monotonic() - t, 2)
        self.assertIsNotNone(process.poll())

    def test_orphaned_helper_fails_closed_without_any_display(self):
        env = {k: v for k, v in os.environ.items() if k not in ("DISPLAY", "WAYLAND_DISPLAY")}
        rejected = subprocess.run([sys.executable, "-B", str(HELPER), "0"], env=env,
                                  input=b"", capture_output=True, check=True, timeout=2)
        self.assertIsNone(json.loads(rejected.stdout))

    def test_local_path_parser_does_not_accept_url_or_escape_components(self):
        for value in ("relative/path", "/", "file:///tmp/not-local-protocol", "http://example.com/xx",
                      "/tmp/../target", "/with/\x00/nul", [], ""):
            self.assertIsNone(local_path(value))

    def test_async_one_job_at_a_time_and_atomic_one_shot_grant(self):
        ready = threading.Event()
        live = {123}
        released = threading.Event()
        def choose(name, mime, cancelled):
            self.assertEqual((name, mime), ("save.dat", "text/plain"))
            ready.set()
            released.wait(1)
            return self.path

        service = AsyncDocumentExport(choose, allowed_pid=live.__contains__, attempt_interval=0)
        self.addCleanup(service.close)
        with self.assertRaises(PermissionError):
            service.begin(456, "save.dat", "text/plain")
        request = service.begin(123, "save.dat", "text/plain")["request"]
        self.assertTrue(ready.wait(1))
        self.assertEqual(service.poll(123, request), {"pending": True})
        self.assertEqual(service.begin(123, "other.dat", "text/plain"), {})
        with self.assertRaises(PermissionError):
            service.poll(456, request)
        released.set()
        deadline = time.monotonic() + 1
        while (result := service.poll(123, request)).get("pending") and time.monotonic() < deadline:
            time.sleep(.005)
        key = result["id"]
        self.assertNotIn(str(self.path), key)
        self.assertFalse(self.path.exists())
        with os.fdopen(service.start(123, key), "wb") as output:
            output.write(b"export\0")
        service.submit_commit(123, key)
        self.assertEqual(self.result(service, 123, key)["status"], "saved")
        self.assertEqual(self.path.read_bytes(), b"export\0")

    def result(self, manager, pid, key):
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            result = manager.poll_commit(pid, key)
            if result["status"] not in ("staging", "finalizing"):
                return result
            time.sleep(.005)
        self.fail("Publication did not settle")

    def start_write(self, manager):
        request = manager.begin(123, "test", "text/plain")["request"]
        deadline = time.monotonic() + 2
        while (result := manager.poll(123, request)).get("pending") and time.monotonic() < deadline:
            time.sleep(.005)
        key = result["id"]
        with os.fdopen(manager.start(123, key), "wb") as output:
            output.write(b"intact")
        return key

    def test_blocked_stage_cancel_and_close_are_immediate_no_file_and_one_job(self):
        good, blocked = threading.Event(), threading.Event()
        class SlowStage(AsyncDocumentExport):
            def _stage(inner, directory, data):
                blocked.set()
                assert good.wait(1)
                return super()._stage(directory, data)

        manager = SlowStage(lambda *_: self.path, allowed_pid=lambda p: p == 123, attempt_interval=0)
        self.addCleanup(manager.close)
        key = self.start_write(manager)
        manager.submit_commit(123, key)
        self.assertTrue(blocked.wait(1))
        t = time.monotonic()
        self.assertEqual(manager.poll_commit(123, key), {"status": "staging"})
        self.assertEqual(manager.cancel_commit(123, key), {"status": "canceled"})
        self.assertEqual(manager.begin(123, "second", "text/plain"), {})
        with manager.lock: job = manager.publication
        manager.close()
        self.assertLess(time.monotonic() - t, .2)
        self.assertFalse(self.path.exists())
        good.set()
        deadline = time.monotonic() + 1
        while not job.worker_done and time.monotonic() < deadline:
            time.sleep(.005)
        self.assertTrue(job.worker_done)
        self.assertEqual(job.status, "canceled")
        self.assertEqual(list(self.root.iterdir()), [])

    def test_blocked_final_link_is_never_acknowledged_canceled_and_close_does_not_wait(self):
        good, blocked = threading.Event(), threading.Event()
        class SlowFinal(AsyncDocumentExport):
            def _make_visible(inner, fd, directory, name):
                blocked.set()
                assert good.wait(1)
                return super()._make_visible(fd, directory, name)

        manager = SlowFinal(lambda *_: self.path, allowed_pid=lambda p: p == 123, attempt_interval=0)
        self.addCleanup(manager.close)
        key = self.start_write(manager)
        manager.submit_commit(123, key)
        self.assertTrue(blocked.wait(1))
        t = time.monotonic()
        self.assertEqual(manager.cancel_commit(123, key), {"status": "finalizing"})
        self.assertEqual(manager.poll_commit(123, key), {"status": "finalizing"})
        with self.assertRaisesRegex(RuntimeError, "already finishing"):
            manager.cancel(123, key)
        self.assertEqual(manager.begin(123, "second", "text/plain"), {})
        with manager.lock: job = manager.publication
        manager.close()
        self.assertLess(time.monotonic() - t, .2)
        self.assertFalse(self.path.exists())
        good.set()
        deadline = time.monotonic() + 1
        while not job.worker_done and time.monotonic() < deadline:
            time.sleep(.005)
        self.assertTrue(job.worker_done)
        self.assertEqual(job.status, "saved")
        self.assertEqual(self.path.read_bytes(), b"intact")

    def test_async_no_overwrite_and_uses_no_named_temporary(self):
        manager = AsyncDocumentExport(lambda *_: self.path, allowed_pid=lambda p: p == 123, attempt_interval=0)
        self.addCleanup(manager.close)
        key = self.start_write(manager)
        self.path.write_bytes(b"already here")
        manager.submit_commit(123, key)
        self.assertEqual(self.result(manager, 123, key), {"status": "failed"})
        self.assertEqual(self.path.read_bytes(), b"already here")
        self.assertEqual(list(self.root.iterdir()), [self.path])

    def test_rejected_write_thread_does_not_leak_pipe_or_dup_directory(self):
        from unittest.mock import patch
        fds = lambda: len(os.listdir("/proc/self/fd"))
        manager = AsyncDocumentExport(lambda *_: self.path, allowed_pid=lambda p: p == 123, attempt_interval=0)
        self.addCleanup(manager.close)
        request = manager.begin(123, "test", "text/plain")["request"]
        timeout = time.monotonic() + 2
        while (result := manager.poll(123, request)).get("pending") and time.monotonic() < timeout:
            time.sleep(.005)
        key = result["id"]
        initial = fds()
        with patch("threading.Thread.start", side_effect=RuntimeError("worker unavailable")):
            with self.assertRaisesRegex(RuntimeError, "worker unavailable"):
                manager.start(123, key)
            self.assertEqual(fds(), initial)
        os.close(manager.start(123, key))
        time.sleep(.03)
        initial = fds()
        with patch("threading.Thread.start", side_effect=RuntimeError("worker unavailable")):
            with self.assertRaisesRegex(RuntimeError, "worker unavailable"):
                manager.submit_commit(123, key)
            self.assertEqual(fds(), initial)

    def test_blocked_picker_keeps_its_worker_slot_until_it_exits_after_cancel(self):
        blocked, release = threading.Event(), threading.Event()
        def choose(*_):
            blocked.set()
            assert release.wait(1)
            return self.path
        manager = AsyncDocumentExport(choose, allowed_pid=lambda p: p == 123, attempt_interval=0)
        self.addCleanup(manager.close)
        key = manager.begin(123, "name", "text/plain")["request"]
        self.assertTrue(blocked.wait(1))
        manager.cancel_selection(123, key)
        for n in range(5):
            self.assertEqual(manager.begin(123, f"next-{n}", "text/plain"), {})
        release.set()
        deadline = time.monotonic() + 1
        while manager.selection_worker is not None and time.monotonic() < deadline:
            time.sleep(.005)
        self.assertIsNone(manager.selection_worker)
        self.assertFalse(self.path.exists())

    def test_picker_expiry_releases_capacity_after_worker_exit_and_leaks_no_fd(self):
        now = [0.0]
        began, release = threading.Event(), threading.Event()
        def choose(_name, _mime, _cancelled):
            began.set()
            assert release.wait(1)
            return self.path
        manager = AsyncDocumentExport(choose, allowed_pid=lambda p: p == 123, attempt_interval=0,
                                      picker_seconds=10, clock=lambda: now[0])
        self.addCleanup(manager.close)
        open_fds = lambda: len(os.listdir("/proc/self/fd"))
        expected_fds = open_fds()
        key = manager.begin(123, "expired", "text/plain")["request"]
        self.assertTrue(began.wait(1))
        now[0] = 11
        self.assertEqual(manager.poll(123, key), {})
        self.assertEqual(manager.begin(123, "not yet", "text/plain"), {})
        release.set()
        deadline = time.monotonic() + 1
        while manager.selection_worker is not None and time.monotonic() < deadline:
            time.sleep(.005)
        self.assertIsNone(manager.selection_worker)
        self.assertEqual(open_fds(), expected_fds)
        new = manager.begin(123, "fresh", "text/plain")["request"]
        deadline = time.monotonic() + 1
        while (result := manager.poll(123, new)).get("pending") and time.monotonic() < deadline:
            time.sleep(.005)
        self.assertIn("id", result)
        manager.close()
        self.assertEqual(open_fds(), expected_fds)
        self.assertFalse(list(self.root.iterdir()))

    def test_processhost_remains_responsive_during_a_blocked_stage(self):
        from android_processes import ProcessHost

        release, blocked = threading.Event(), threading.Event()
        class SlowStage(AsyncDocumentExport):
            def _stage(inner, directory, data):
                blocked.set()
                assert release.wait(1)
                return super()._stage(directory, data)
        real_pid = os.getpid()
        manager = SlowStage(lambda *_: self.path, allowed_pid=lambda p: p == real_pid, attempt_interval=0)
        self.addCleanup(manager.close)
        host = object.__new__(ProcessHost)
        host.document_export, host.task_visible, host.notifier, host.links = manager, None, None, []
        host.token, host.lock = "private test socket only", threading.Lock()

        def request(operation, **values):
            incoming, outgoing = socket.socketpair()
            with incoming, outgoing:
                packet = json.dumps(dict(operation=operation, token=host.token, **values)).encode()
                outgoing.sendall(struct.pack("!I", len(packet)) + packet)
                host.serve(incoming)
                length = struct.unpack("!I", ProcessHost.receive(outgoing, 4))[0]
                return json.loads(ProcessHost.receive(outgoing, length))

        selection = manager.begin(real_pid, "x", "text/plain")["request"]
        end = time.monotonic() + 1
        while (chosen := manager.poll(real_pid, selection)).get("pending") and time.monotonic() < end:
            time.sleep(.005)
        key = chosen["id"]
        with os.fdopen(manager.start(real_pid, key), "wb") as stream:
            stream.write(b"not visible while blocked")
        self.assertEqual(request("document_commit", id=key), {"status": "staging"})
        self.assertTrue(blocked.wait(1))
        t = time.monotonic()
        self.assertEqual(request("poll_task"), {})
        self.assertEqual(request("document_cancel_commit", id=key), {"status": "canceled"})
        self.assertLess(time.monotonic() - t, .2)
        release.set()
        self.assertFalse(self.path.exists())

    def test_cancel_revokes_pending_result_even_if_picker_accepts_late(self):
        finished = threading.Event()
        def choose(name, mime, cancelled):
            if cancelled.wait(1):
                finished.set()
            return self.path

        service = AsyncDocumentExport(choose, allowed_pid=lambda p: p == 123, attempt_interval=0)
        self.addCleanup(service.close)
        request = service.begin(123, "abc", "text/plain")["request"]
        service.cancel_selection(123, request)
        self.assertTrue(finished.wait(1))
        self.assertEqual(list(self.root.iterdir()), [])
        with self.assertRaises(PermissionError):
            service.poll(123, request)

    def test_opt_in_requires_display_exact_main_pid_and_unstopped_app(self):
        session = type("S", (), {"snapshot": lambda s: {"state": "running", "pid": 42},
                                 "stop": threading.Event()})()
        for metadata, environment in [
            ({"package": "org.bifrost.fixture"}, {"WAYLAND_DISPLAY": "disabled-test"}),
            ({"package": "org.bifrost.fixture"}, {"BIFROST_ANDROID_FILE_EXPORT": "1"}),
            ({"system": True, "package": "org.bifrost.fixture"},
             {"DISPLAY": "disabled-test", "BIFROST_ANDROID_FILE_EXPORT": "1"}),
            ({"package": "com.google.android.gms"}, {"DISPLAY": "disabled-test", "BIFROST_ANDROID_FILE_EXPORT": "1"})]:
            self.assertIsNone(managed_document_export(metadata, session, environment))
            self.assertNotIn("BIFROST_ANDROID_FILE_EXPORT", environment)

        environment = {"WAYLAND_DISPLAY": "disabled-test", "BIFROST_ANDROID_FILE_EXPORT": "1"}
        service = managed_document_export({"package": "org.bifrost.fixture"}, session, environment)
        self.addCleanup(service.close)
        self.assertTrue(service.allowed_pid(42))
        self.assertFalse(service.allowed_pid(140))
        session.stop.set()
        self.assertFalse(service.allowed_pid(42))
        self.assertNotIn("BIFROST_ANDROID_FILE_EXPORT", environment)

    @unittest.skipUnless(os.environ.get("QT_QPA_PLATFORM") == "offscreen"
                         or os.environ.get("BIFROST_FIXTURE_COMPOSITOR") == "private",
                         "explicit offscreen or isolated compositor test only")
    def test_qt_dialog_cancel_accept_and_no_overwrite(self):
        if os.environ.get("BIFROST_FIXTURE_COMPOSITOR") == "private":
            self.assertEqual(os.environ.get("WAYLAND_DISPLAY"), "asgard-sage-local")
            self.assertTrue((Path(os.environ["XDG_RUNTIME_DIR"]) / "asgard-sage-local").is_socket())
            self.assertTrue((Path(os.environ["XDG_RUNTIME_DIR"]) / ".sage-fixture-only").is_file())
        from qt_binding.QtWidgets import QApplication, QDialog, QFileDialog, QLineEdit
        from qt_binding.QtCore import QTimer

        app = QApplication.instance() or QApplication(["asgard-offscreen-test"])
        warning = Mock()
        dialog = save_dialog(QFileDialog, warning, "org.bifrost.fixture", "chosen", directory=self.root)
        self.assertEqual(dialog.selectedFiles(), [str(self.root / "chosen")])
        self.assertIn("org.bifrost.fixture", dialog.windowTitle())
        QTimer.singleShot(100, dialog.reject)
        self.assertEqual(dialog.exec(), QDialog.DialogCode.Rejected)
        self.assertEqual(list(self.root.iterdir()), [])
        existing = self.root / "existing"
        existing.write_bytes(b"unchanged")

        def accept_new_selection():
            dialog.findChild(QLineEdit, "fileNameEdit").setText("existing")
            dialog.accept()
            dialog.findChild(QLineEdit, "fileNameEdit").setText("new")
            dialog.accept()

        QTimer.singleShot(100, accept_new_selection)
        QTimer.singleShot(2500, dialog.reject)  # a platform or activation regression must fail instead of hanging
        self.assertEqual(dialog.exec(), QDialog.DialogCode.Accepted)
        warning.warning.assert_called_once()
        self.assertEqual(dialog.selectedFiles(), [str(self.root / "new")])
        self.assertFalse((self.root / "new").exists())
        self.assertEqual(existing.read_bytes(), b"unchanged")


if __name__ == "__main__":
    unittest.main()
