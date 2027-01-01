"""Offline coverage for the release detector, installer handoff and launcher update flow."""
import hashlib
import io
import json
import os
from pathlib import Path
import tempfile
import threading
import time
import unittest
from unittest.mock import Mock, patch
from urllib.request import Request

import android_updates as update

PAYLOAD = b"a private offline fixture, not executable bytes" * 10
SHA = hashlib.sha256(PAYLOAD).hexdigest()


def release(version="2.1.0", **overrides):
    tag = "v" + version
    name = f"Bifrost-Installer-{version}-x86_64.AppImage"
    asset = dict(name=name, state="uploaded", browser_download_url=f"{update.RELEASES}/download/{tag}/{name}",
                 digest="sha256:" + SHA, size=len(PAYLOAD))
    return dict(dict(tag_name=tag, html_url=f"{update.RELEASES}/tag/{tag}", draft=False, prerelease=False,
                     assets=[asset]), **overrides)


class UpdateTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.home = Path(tmp.name).resolve()
        self.prefix = self.home / "Alternate Asgard"
        self.tree = self.prefix / update.ASGARD_TREE
        self.cache = self.home / "cache"
        self.base = update.Install("appimage", self.prefix, "2.0.0", "abcdef01", SHA)
        self.probe = update.select_release(self.base, [release()])
        self.stop = threading.Event()

    def write(self, path, data, executable=False):
        path = self.prefix / path
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        if executable:
            path.chmod(0o755)
        return path

    def package(self):
        self.write(update.APPIMAGE_RECORD, json.dumps(dict(asgard=True, version="2.0.0", revision="abcdef01",
                                                         emulator=SHA)).encode())
        self.write(self.tree / ".asgard-install",
                   json.dumps(dict(complete=True, format=1, source_revision=None, emulator={"sha256": SHA})).encode())
        self.write("bin/asgard", b"launcher", True)
        self.write("bin/bifrost-emu", PAYLOAD, True)
        python = self.write("share/bifrost/runtime/python/bin/python3.12", b"python", True)
        python.with_name("python3").symlink_to(python.name)

    def test_install_provenance_uses_running_tree_and_checks_pairing(self):
        if os.geteuid() == 0:
            self.skipTest("root cannot use the AppImage update route")
        self.package()
        self.assertEqual(update.inspect_install(self.tree, home=self.home), self.base)
        self.write("bin/bifrost-emu", PAYLOAD + b"newer local build", True)
        self.assertEqual(update.inspect_install(self.tree, home=self.home).kind, "unknown")
        self.write(self.tree / ".asgard-install", b'{"complete":true,"format":1,"source_revision":"aabbccdd"}')
        self.assertEqual(update.inspect_install(self.tree, home=self.home).kind, "source")

    def test_unsupported_layouts_never_offer_installer(self):
        for path, kind in [("/usr/local/share/bifrost/asgard", "system"),
                           ("/usr/share/bifrost/asgard", "package"), ("/opt/external/tree", "unknown")]:
            with self.subTest(path=path):
                found = update.inspect_install(path)
                self.assertEqual(found.kind, kind)
                self.assertIsNone(update.select_release(found, [release()]).asset)
        self.write("Makefile", b"source")
        self.assertEqual(update.inspect_install(self.prefix).kind, "source")

    def test_version_order_not_release_order_and_stable_skips_preview_even_when_misflagged(self):
        data = [release("2.3.0-rc.2"), release("2.0.0"), release("2.1.0"),
                release("2.3.0-rc.10"), release("9.1.1", draft=True), release("9.2.1", prerelease=True)]
        self.assertEqual(update.select_release(self.base, data).version, "2.1.0")
        preview = update.Install("appimage", self.prefix, "2.3.0-rc.1")
        self.assertEqual(update.select_release(preview, data[:-1]).version, "2.3.0-rc.10")
        self.assertEqual(update.select_release(preview, [release("2.3.0-rc.2"), release("2.3.0")]).version, "2.3.0")
        self.assertLess(update.version_key("2.1.0-alpha"), update.version_key("2.1.0-alpha.0"))
        current = update.select_release(self.base, [release("2.0.0")])
        self.assertIn("up to date", current.note)
        self.assertIsNone(current.asset)
        self.assertIsNone(update.select_release(self.base, [release("1.4.0")]).asset)

    def test_a_source_install_hears_its_version_and_how_to_update(self):
        source = update.Install("source", self.prefix, revision="aabbccdd")
        behind = update.select_release(source, [release()], installed="2.0.0")
        self.assertEqual((behind.note, behind.latest, behind.asset), ("2.1.0 is available. You have 2.0.0.", False, None))
        self.assertIn("git pull\n    sh install.sh", source.directions)
        same = update.select_release(source, [release()], installed="2.1.0")
        self.assertEqual((same.note, same.latest), ("2.1.0 is up to date.", True))
        ahead = update.select_release(source, [release()], installed="2.2.0")
        self.assertEqual((ahead.note, ahead.latest), ("You have 2.2.0; no newer release was found.", True))
        unknown = update.select_release(source, [release()], installed="version")
        self.assertEqual((unknown.note, unknown.latest), ("Latest published stable release: 2.1.0.", False))

    def test_bad_or_absent_artifact_does_not_fall_back_to_another_version(self):
        cases = (dict(name="setup.AppImage"), dict(digest=None), dict(digest="sha256:abc"),
                 dict(size=0), dict(browser_download_url="https://example.org/Bifrost-Installer.AppImage"),
                 dict(state="new"))
        for bad in cases:
            with self.subTest(bad=bad):
                latest = release()
                latest["assets"][0].update(bad)
                status = update.select_release(self.base, [latest, release("2.0.1")])
                self.assertEqual(status.version, "2.1.0")
                self.assertIsNone(status.asset)
        self.assertIsNone(update.select_release(self.base, [release()], machine="aarch64").asset)
        latest = release()
        latest["assets"] *= 2
        self.assertIsNone(update.select_release(self.base, [latest]).asset)

    def test_malformed_wrong_origin_or_offline_check_fails_closed(self):
        with patch.object(update, "inspect_install", return_value=self.base):
            cases = [b"fail", b"null", b'["release"]',
                     json.dumps([release(html_url="https://github.com/some-fork/project/releases/tag/v2.1.0")]).encode()]
            for response in cases:
                with self.assertRaises(update.UpdateError):
                    update.check(self.tree, fetch=lambda _: io.BytesIO(response))
            def offline(_):
                raise OSError("network is down")
            with self.assertRaisesRegex(update.UpdateError, "reach GitHub"):
                update.check(self.tree, fetch=offline)
            fetch = Mock(return_value=io.BytesIO(json.dumps([release()]).encode()))
            self.assertEqual(update.check(self.tree, fetch=fetch).asset.sha, SHA)
            fetch.assert_called_once_with(update.API_RELEASES)

    def test_redirect_must_remain_on_github_asset_cdn(self):
        handler = update.ReleaseRedirect()
        signed = "https://release-assets.githubusercontent.com/id/project?token=fixture"
        request = Request(self.probe.asset.url)
        self.assertEqual(handler.redirect_request(request, None, 302, "", {}, signed).full_url, signed)
        for url in ("https://example.org/payload", "http://release-assets.githubusercontent.com/id",
                    "https://release-assets.githubusercontent.com@example.org/file", signed + "#fragment"):
            with self.assertRaises(update.UpdateError):
                handler.redirect_request(request, None, 302, "", {}, url)
        with self.assertRaises(update.UpdateError):
            handler.redirect_request(Request(update.API_RELEASES), None, 302, "", {}, signed)

    def test_download_does_not_execute_and_handoff_requires_separate_choice(self):
        with patch.object(update, "inspect_install", return_value=self.base):
            path = update.download(self.probe, self.stop, lambda _: None, self.tree,
                                   fetch=lambda _: io.BytesIO(PAYLOAD), cache=self.cache)
            self.assertFalse(os.access(path, os.X_OK))
            self.assertEqual(path.read_bytes(), PAYLOAD)
            launch = Mock()
            with self.assertRaisesRegex(update.UpdateError, "setup still running"):
                update.open_installer(self.probe, path, self.tree, lambda: "setup still running", launch=launch)
            launch.assert_not_called()
            with patch.dict(os.environ, {"APPDIR": "/not/the/installer"}):
                update.open_installer(self.probe, path, self.tree, lambda: None, launch=launch)
            args, kwargs = launch.call_args
            self.assertEqual(args[0], [str(path), "--prefix", str(self.prefix)])
            self.assertNotIn("APPDIR", kwargs["env"])
            self.assertTrue(kwargs["start_new_session"])
            launch.reset_mock()
            path.write_bytes(b"changed")
            with self.assertRaisesRegex(update.UpdateError, "changed"):
                update.open_installer(self.probe, path, self.tree, lambda: None, launch=launch)
            launch.assert_not_called()

    def test_cancel_failures_and_wrong_hash_leave_no_download(self):
        with patch.object(update, "inspect_install", return_value=self.base):
            for payload in (PAYLOAD[:-1], b"wrong".ljust(len(PAYLOAD), b"!"), PAYLOAD + b"extra"):
                with self.assertRaises(update.UpdateError):
                    update.download(self.probe, self.stop, lambda _: None, self.tree,
                                    fetch=lambda _: io.BytesIO(payload), cache=self.cache)
                self.assertEqual(list(self.cache.iterdir()), [])
            with self.assertRaises(update.Cancelled):
                update.download(self.probe, self.stop, lambda _: self.stop.set(), self.tree,
                                fetch=lambda _: io.BytesIO(PAYLOAD), cache=self.cache)
            self.assertEqual(list(self.cache.iterdir()), [])
        with patch.object(update, "inspect_install", return_value=update.Install("source")):
            fetch = Mock()
            with self.assertRaisesRegex(update.UpdateError, "changed"):
                update.download(self.probe, self.stop, lambda _: None, self.tree, fetch=fetch, cache=self.cache)
            fetch.assert_not_called()


    def test_cache_rejects_redirect_or_writable_directory_and_discard_cleans_log(self):
        outside = self.home / "external"
        outside.mkdir()
        cache = self.home / ".cache"
        with patch.object(Path, "home", return_value=self.home):
            cache.symlink_to(outside, target_is_directory=True)
            with self.assertRaisesRegex(update.UpdateError, "privately owned"):
                update.cache_directory()
            cache.unlink()
            cache.mkdir(mode=0o777)
            cache.chmod(0o777)
            with self.assertRaisesRegex(update.UpdateError, "privately owned"):
                update.cache_directory()
            cache.chmod(0o700)
            private = update.cache_directory()
            self.assertEqual(private, cache / "bifrost/updates")
            with patch.object(update, "inspect_install", return_value=self.base):
                path = update.download(self.probe, self.stop, lambda _: None, self.tree,
                                       fetch=lambda _: io.BytesIO(PAYLOAD))
                path.with_suffix(".log").write_text("installer fixture log")
                update.discard(path)
            self.assertEqual(list(private.iterdir()), [])

    def test_installer_exit_and_stored_result_are_distinct(self):
        path = self.write("cached.AppImage", PAYLOAD)
        path.with_suffix(".log").write_text("AppImages require FUSE to run.")
        with patch.object(update, "inspect_install", return_value=self.base):
            success, note = update.installer_result(self.probe, path, self.tree, 1)
            self.assertFalse(success)
            self.assertIn("FUSE", note)
            self.assertIn("manually", note)
            self.assertFalse(update.installer_result(self.probe, path, self.tree, 0)[0])
        updated = update.Install("appimage", self.prefix, "2.1.0", "abcdef02", SHA)
        with patch.object(update, "inspect_install", return_value=updated):
            self.assertTrue(update.installer_result(self.probe, path, self.tree, 0)[0])
            self.assertFalse(update.installer_result(self.probe, path, self.tree, 2)[0])

    def test_session_audit_reads_new_and_hidden_managed_records_and_fails_closed(self):
        from android_sessions import update_session_blocker
        state = self.home / "android"
        state.mkdir()
        self.assertIsNone(update_session_blocker(state))
        hidden = state / "com.google.android.gms/managed/session.json"
        hidden.parent.mkdir(parents=True)
        hidden.write_text(json.dumps({"state": "preparing", "supervisor_pid": os.getpid(), "pid": None}))
        self.assertIn("Google", update_session_blocker(state))
        hidden.write_text(json.dumps({"state": "closed"}))
        self.assertIsNone(update_session_blocker(state))
        new = state / "org.example.game/managed/session.json"
        new.parent.mkdir(parents=True)
        new.write_text(json.dumps({"state": "running", "supervisor_pid": os.getpid(), "pid": os.getpid()}))
        self.assertIn("Close running", update_session_blocker(state))
        new.write_text('{"state":"stopped"}')
        self.assertIsNone(update_session_blocker(state))
        new.write_text('{not JSON}')
        self.assertIn("Couldn't confirm", update_session_blocker(state))
        with patch.object(Path, "iterdir", side_effect=PermissionError("unreadable")):
            self.assertIn("Couldn't confirm", update_session_blocker(state))


    def test_session_audit_blocks_existing_package_lock_after_terminal_state(self):
        import fcntl
        from android_sessions import update_session_blocker
        state = self.home / "android"
        app = state / "com.example.managed"
        record = app / "managed/session.json"
        record.parent.mkdir(parents=True)
        lockfile = app / ".install.lock"
        record.write_text('{"state":"exited"}')
        self.assertIsNone(update_session_blocker(state))
        self.assertFalse(lockfile.exists())   # a read-only preflight never creates the lock
        with lockfile.open("a+b") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            self.assertIn("cleanup", update_session_blocker(state))
            record.unlink()   # an APK install can take the lock before any session exists
            self.assertIn("installation", update_session_blocker(state))
        self.assertIsNone(update_session_blocker(state))
        lockfile.unlink()
        lockfile.symlink_to(record)
        self.assertIn("Couldn't confirm", update_session_blocker(state))
        lockfile.unlink()
        os.mkfifo(lockfile)
        self.assertIn("Couldn't confirm", update_session_blocker(state))


class UpdateDialogTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            from qt_binding.QtWidgets import QApplication
        except ImportError:
            raise unittest.SkipTest("no Qt binding")
        with patch.dict(os.environ, {"QT_QPA_PLATFORM": "offscreen"}):
            cls.application = QApplication.instance() or QApplication([])

    def visible_parent(self):
        from qt_binding.QtWidgets import QWidget
        parent = QWidget(); parent.show()

        def close():
            parent.close()
            parent.deleteLater()
            self.application.processEvents()

        self.addCleanup(close)
        return parent

    def test_download_and_install_are_separate_cancelable_actions(self):
        from qt_binding.QtCore import QTimer
        from qt_binding.QtWidgets import QLabel, QPushButton
        parent = self.visible_parent()
        root = Path("/home/fixture/local/share/bifrost/asgard")
        call_status = update.select_release(update.Install("appimage", root.parents[2], "2.0.0"), [release()])
        with tempfile.TemporaryDirectory() as tmp:
            for outcome in ("cancel", "updated", "fuse"):
                path = Path(tmp) / outcome / "fixture.AppImage"
                path.parent.mkdir()
                trace, failures, installing = [], [], []
                process = Mock(); process.poll.return_value = None
                busy = Mock(return_value="Close running apps first.")
                def fake_download(*args):
                    trace.append("download")
                    path.write_bytes(PAYLOAD)
                    return path
                def fake_launch(_status, _path, _root, blocker):
                    if detail := blocker():
                        raise update.UpdateError(detail)
                    trace.append("run")
                    return process
                def fake_result(*args):
                    trace.append("exit")
                    return (True, "Update verified") if outcome == "updated" else (False, "FUSE unavailable")
                def click():
                    dialog = self.application.activeModalWidget()
                    if dialog is None or not dialog.isVisible():
                        return
                    buttons = {b.text(): b for b in dialog.findChildren(QPushButton) if b.isVisible()}
                    message = dialog.findChild(QLabel).text()
                    if time.monotonic() - started > 5:
                        failures.append("update dialog did not reach expected state")
                        process.poll.return_value = 2; dialog.reject()
                    elif not trace and "Download…" in buttons:
                        buttons["Close" if outcome == "cancel" else "Download…"].click()
                    elif trace == ["download"] and "Open installer…" in buttons:
                        buttons["Open installer…"].click()
                        if busy.return_value is not None:
                            if "Close running apps first" not in dialog.findChild(QLabel).text() or trace != ["download"]:
                                failures.append("busy session did not prevent opening")
                            busy.return_value = None
                    elif trace == ["download", "run"] and process.poll.return_value is None:
                        dialog.reject()
                        if not dialog.isVisible() or buttons["Close"].isEnabled() or "Waiting for the installer" not in message:
                            failures.append("launcher could run work during installer")
                        process.poll.return_value = 0 if outcome == "updated" else 1
                    elif trace[-1:] == ["exit"]:
                        detail = "Update verified" if outcome == "updated" else "FUSE unavailable"
                        if detail not in message or not dialog.isVisible():
                            failures.append("installer exit was not reported")
                        buttons["Close Asgard" if outcome == "updated" else "Close"].click()
                timer = QTimer(parent); timer.timeout.connect(click); timer.start(20)
                started = time.monotonic()
                with patch.object(update, "check", return_value=call_status), \
                        patch.object(update, "download", side_effect=fake_download), \
                        patch.object(update, "open_installer", side_effect=fake_launch), \
                        patch.object(update, "installer_result", side_effect=fake_result):
                    self.assertEqual(update.dialog(parent, root, busy, installing.append), outcome == "updated")
                timer.stop(); timer.timeout.disconnect(); timer.deleteLater(); self.application.processEvents()
                self.assertEqual(trace, [] if outcome == "cancel" else ["download", "run", "exit"])
                self.assertEqual(installing, {"cancel": [], "updated": [True], "fuse": [True, False]}[outcome])
                self.assertFalse(failures)
                self.assertFalse(path.exists())

    def test_launcher_gate_checks_setup_and_fresh_state_not_cached_rows(self):
        from qt_binding.QtCore import QSettings
        import android_launcher
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            state, default = base / "state", base / "default"
            state.mkdir(); default.mkdir()
            settings = QSettings(str(base / "test.ini"), QSettings.Format.IniFormat)
            window = android_launcher.build(state, self.application, settings=settings, pads=False)
            window.timer.stop()
            try:
                with patch.object(android_launcher.android_paths, "state_root", return_value=default):
                    window.setting_up = True
                    self.assertIn("finish setting up", window.update_blocker())
                    window.setting_up = False
                    window.apps = []  # current library listing predates a window opened outside it
                    self.assertIsNone(window.update_blocker())
                    record = default / "com.google.android.gms/managed/session.json"
                    record.parent.mkdir(parents=True)
                    record.write_text(json.dumps({"state": "preparing", "supervisor_pid": os.getpid(), "pid": None}))
                    self.assertIn("Google", window.update_blocker())
                    record.write_text('{"state":"exited"}')
                    self.assertIsNone(window.update_blocker())
                    window.pending["org.example.game"] = "play"
                    self.assertIn("launch commands", window.update_blocker())
            finally:
                window.close(); window.deleteLater(); self.application.processEvents()

    def test_source_uses_manual_route_and_shows_network_error(self):
        from qt_binding.QtCore import QTimer
        from qt_binding.QtWidgets import QLabel, QPushButton
        parent = self.visible_parent()
        root = Path("/usr/local/share/bifrost/asgard")
        call_status = update.select_release(update.Install("system", Path("/usr/local")), [release()])
        for response, expected in ((call_status, "sudo make install"), (update.UpdateError("Offline"), "Offline")):
            found, clipped = [], []
            def close_when_ready():
                dialog = self.application.activeModalWidget()
                if dialog is None or not dialog.isVisible():
                    return
                label = dialog.findChild(QLabel)
                if expected in label.text():
                    self.application.processEvents()      # the layout answers the new text
                    found.append([b.text() for b in dialog.findChildren(QPushButton) if b.isVisible()])
                    clipped.append(label.height() < label.heightForWidth(label.width()))
                    dialog.reject()
                elif time.monotonic() - started > 5:
                    dialog.reject()
            timer = QTimer(parent); timer.timeout.connect(close_when_ready); timer.start(20)
            started = time.monotonic()
            worker = patch.object(update, "check", side_effect=response) if isinstance(response, Exception) else patch.object(
                update, "check", return_value=response)
            with worker, patch.object(update, "open_installer") as installer:
                update.dialog(parent, root, lambda: None)
                installer.assert_not_called()
            timer.stop(); timer.timeout.disconnect(); timer.deleteLater(); self.application.processEvents()
            self.assertEqual(found, [["Release page…", "Update instructions…", "Close"]])
            self.assertEqual(clipped, [False])            # the window opened for one line and cut longer text off


if __name__ == "__main__":
    unittest.main()
