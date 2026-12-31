#!/usr/bin/env python3
"""Links the desktop hands back to a running Android app (android_links), such as the end of a sign-in in the browser.

Needs no emulator and changes nothing outside its temporary folder. test_android_package.py's
test_managed_link_reaches_the_running_app covers the way into the app."""
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

import android_links
import android_processes
import android_sessions

MANIFEST = """\
N: android=http://schemas.android.com/apk/res/android (line=1)
  E: manifest (line=1)
    E: application (line=2)
      E: activity (line=3)
        A: http://schemas.android.com/apk/res/android:name(0x01010003)=".Main" (Raw: ".Main")
        A: http://schemas.android.com/apk/res/android:exported(0x01010010)=true
          E: intent-filter (line=4)
              E: action (line=5)
                A: http://schemas.android.com/apk/res/android:name(0x01010003)="android.intent.action.VIEW" (Raw: "android.intent.action.VIEW")
              E: category (line=6)
                A: http://schemas.android.com/apk/res/android:name(0x01010003)="android.intent.category.BROWSABLE" (Raw: "android.intent.category.BROWSABLE")
              E: category (line=7)
                A: http://schemas.android.com/apk/res/android:name(0x01010003)="android.intent.category.DEFAULT" (Raw: "android.intent.category.DEFAULT")
%s"""


def manifest(*schemes, exported="true", category="BROWSABLE"):
    data = "".join(
        f'              E: data (line={8 + i})\n                A: http://schemas.android.com/apk/res/android:scheme(0x01010027)='
        f'"{scheme}" (Raw: "{scheme}")\n' for i, scheme in enumerate(schemes))
    return (MANIFEST % data).replace("(0x01010010)=true", "(0x01010010)=" + exported).replace("BROWSABLE", category)


class SchemeTests(unittest.TestCase):
    def schemes(self, text):
        return android_links.manifest_schemes(android_links.preflight.xmltree_nodes(text))

    def test_the_apps_own_schemes_are_read_from_its_browsable_filters(self):
        self.assertEqual(self.schemes(manifest("mygame", "other.app")), ["mygame", "other.app"])

    def test_schemes_that_belong_to_the_desktop_are_never_taken(self):
        self.assertEqual(self.schemes(manifest("http", "https", "file", "javascript", "mailto", "steam", "MyGame", "a b", "x;y", "ok")), ["ok"])

    def test_a_filter_no_browser_may_use_does_not_count(self):
        self.assertEqual(self.schemes(manifest("mygame", exported="false")), [])
        self.assertEqual(self.schemes(manifest("mygame", category="HOME")), [])

    def test_only_a_plain_link_with_an_apps_scheme_is_accepted(self):
        self.assertEqual(android_links.checked("mygame://auth/x?code=1#y"), "mygame")
        for bad in ("https://example.test/", "file:///etc/passwd", "javascript:alert(1)", "mygame", "--option", "mygame://a b",
                    "mygame://a\nb", "mygame://\x00", "mygame://" + "x" * 9000, "", None, 5):
            with self.assertRaises(ValueError, msg=repr(bad)): android_links.checked(bad)


class LinkTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="asgard-links-")
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.state = self.root / "state"
        self.enterContext(patch.dict(os.environ, {"XDG_DATA_HOME": str(self.root / "data"),
                                                      "XDG_DATA_DIRS": str(self.root / "system")}))

    def app(self, package, *schemes, system=False):
        app = self.state / package
        code = app / "rootfs/data/app" / package
        code.mkdir(parents=True)
        (code / "base.apk").write_bytes(b"")
        (app / "package.json").write_text(json.dumps({"package": package, "guest_code": "/data/app/" + package,
                                                      "source_sha256": "1", "system": system}))
        self.manifests = getattr(self, "manifests", {})
        self.manifests[str(code / "base.apk")] = manifest(*schemes)
        return app

    def register(self):
        with patch.object(android_links.preflight, "run", side_effect=lambda command: self.manifests[command[-1]]) as run:
            path = android_links.register(self.state, "aapt2")
        return path, run.call_count

    def test_one_hidden_entry_hands_every_apps_links_to_asgard(self):
        self.app("org.example.one", "one", "shared")
        self.app("org.example.two", "two", "shared")
        path, _ = self.register()
        lines = path.read_text().splitlines()
        self.assertIn("MimeType=x-scheme-handler/one;x-scheme-handler/shared;x-scheme-handler/two;", lines)
        self.assertIn("NoDisplay=true", lines)
        command = next(line for line in lines if line.startswith("Exec="))
        self.assertTrue(command.endswith(f"--state-root {self.state.resolve()} open-link %u"), command)
        self.assertEqual(self.register()[1], 0, "the manifests are read once")

    def test_the_entry_goes_with_the_last_app_that_has_links(self):
        app = self.app("org.example.one", "one")
        path, _ = self.register()
        (app / "package.json").unlink()
        self.assertIsNone(self.register()[0])
        self.assertFalse(path.exists())

    def test_an_entry_of_another_library_is_left_alone(self):
        self.app("org.example.one", "one")
        path = android_links.entry_path()
        path.parent.mkdir(parents=True)
        path.write_text("[Desktop Entry]\nName=Mine\n")
        self.assertIsNone(self.register()[0])
        self.assertEqual(path.read_text(), "[Desktop Entry]\nName=Mine\n")

    def test_a_scheme_another_program_handles_is_left_to_it(self):
        self.app("org.example.one", "one", "chat", "music")
        for folder, name, scheme in (("system", "chat.desktop", "Chat"), ("data", "kde/music.desktop", "music")):
            entry = self.root / folder / "applications" / name
            entry.parent.mkdir(parents=True)
            entry.write_text(f"[Desktop Entry]\nName=Other\nMimeType=text/plain;x-scheme-handler/{scheme};\n")
        path, _ = self.register()
        self.assertIn("MimeType=x-scheme-handler/one;", path.read_text().splitlines())
        self.assertEqual(self.register()[0], path)         # its own entry does not count as another program
        (self.root / "system/applications/chat.desktop").unlink()
        self.register()
        self.assertIn("MimeType=x-scheme-handler/chat;x-scheme-handler/one;", path.read_text().splitlines())

    def test_a_system_app_takes_no_links(self):
        self.app("org.example.system", "one", system=True)
        self.assertIsNone(self.register()[0])

    def deliver(self, url, sessions):
        sent = []
        def control(app, operation="status", **fields):
            if operation == "open_link": sent.append((app.name, fields["url"]))
            return sessions[app.name]
        with patch.object(android_links, "control", control):
            return android_links.open_link(self.state, url), sent

    def test_a_link_goes_to_the_running_app_that_declares_it(self):
        self.app("org.example.one", "one"); self.app("org.example.two", "two"); self.register()
        running = dict(state="running")
        self.assertEqual(self.deliver("two://x", {"org.example.one": running, "org.example.two": running}),
                         ("org.example.two", [("org.example.two", "two://x")]))

    def test_of_two_apps_with_the_scheme_the_last_to_open_the_browser_gets_it(self):
        self.app("org.example.one", "s"); self.app("org.example.two", "s"); self.register()
        sessions = {"org.example.one": dict(state="running", browser_opened_at=9), "org.example.two": dict(state="running")}
        self.assertEqual(self.deliver("s://x", sessions)[1], [("org.example.one", "s://x")])

    def test_two_possible_apps_that_opened_no_browser_get_nothing(self):
        # A link can carry a sign-in code: it is not given to an app by guesswork.
        self.app("org.example.one", "s"); self.app("org.example.two", "s"); self.register()
        running = dict(state="running")
        with self.assertRaises(ValueError): self.deliver("s://x", {"org.example.one": running, "org.example.two": running})

    def test_a_link_for_no_running_app_is_refused_without_repeating_it(self):
        self.app("org.example.one", "one"); self.register()
        with self.assertRaises(ValueError) as refused:
            self.deliver("one://x?code=secret", {"org.example.one": dict(state="stopped")})
        self.assertNotIn("secret", str(refused.exception))


class SessionTests(unittest.TestCase):
    def test_a_link_travels_through_the_sessions_control_socket(self):
        with tempfile.TemporaryDirectory() as directory:
            app = Path(directory) / "org.example.one"
            app.mkdir()
            received = []
            with android_sessions.Session(app, "org.example.one", 10000) as session:
                url = "one://x?code=" + "c" * 7000
                self.assertIn("error", android_sessions.control(app, "open_link", url=url))
                session.link_control = received.append
                self.assertNotIn("error", android_sessions.control(app, "open_link", url=url))
                self.assertIn("error", android_sessions.control(app, "open_link", url="https://example.test/"))
                self.assertEqual(received, [url])
                self.assertNotIn("code=", json.dumps(session.snapshot()))


class ProcessHostTests(unittest.TestCase):
    def test_the_app_fetches_its_links_once_with_its_task_poll(self):
        import test_android_notify
        case = test_android_notify.ProcessHostOperationTests()
        self.addCleanup(case.doCleanups)
        case.setUp()
        case.host.open_link("one://a"); case.host.open_link("one://b")
        self.assertEqual(case.ask(operation="poll_task"), {"links": ["one://a", "one://b"]})
        self.assertEqual(case.ask(operation="poll_task"), {})
        for i in range(20): case.host.open_link(f"one://{i}")
        self.assertEqual(case.ask(operation="poll_task")["links"], [f"one://{i}" for i in range(12, 20)])


if __name__ == "__main__":
    unittest.main()
