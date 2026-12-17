"""Exercise the shared native desktop registry without a desktop session."""

import ctypes
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "Android"))
import android_desktop as desktop

BARE = "org.bifrostemu.Bare.p" + "1" * 32


class DesktopRegistryTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.apps = self.root / "applications"
        self.apps.mkdir()
        self.library = desktop.registry()
        self.assertIsNotNone(self.library, "run make all first")

    def publish(self, fields, apps=None):
        return self.library.bifrost_desktop_publish_v1(os.fsencode(apps or self.apps), ctypes.byref(fields))

    def test_asgard_rendered_bytes_and_silent_owned_update(self):
        fields = desktop.entry_fields("asgard-org.example.game", "Game\nName \\ test", "/app run",
                                     icon="/app/icon.png", visible=False, comment="Android app running on Bifrost",
                                     categories="Game;", package="org.example.game", state="/android/state")
        expected = ("[Desktop Entry]\nType=Application\nVersion=1.5\nName=Game Name \\\\ test\n"
                    "Comment=Android app running on Bifrost\nExec=/app run\nTerminal=false\nCategories=Game;\n"
                    "StartupWMClass=asgard-org.example.game\nNoDisplay=true\nIcon=/app/icon.png\n"
                    "X-Asgard-Package=org.example.game\nX-Asgard-State=/android/state\n")
        self.assertEqual(desktop.render_entry(fields), expected)
        self.assertEqual(self.publish(fields), 1)
        target = self.apps / "asgard-org.example.game.desktop"
        self.assertEqual(target.read_text(), expected)
        initial = target.stat().st_ino
        self.assertEqual(self.publish(fields), 1)
        self.assertEqual(target.stat().st_ino, initial)
        fields.name = b"Changed"
        self.assertEqual(self.publish(fields), 1)
        self.assertNotEqual(target.stat().st_ino, initial)
        self.assertIn("Name=Changed\n", target.read_text())
        fields.state = b"/different"
        self.assertEqual(self.publish(fields), 0)
        self.assertIn("X-Asgard-State=/android/state\n", target.read_text())

    def test_android_retains_its_existing_package_id_grammar(self):
        package = "org." + "a" * 196 + ".123"
        identity = "asgard-" + package
        fields = desktop.entry_fields(identity, "Game", "/app run",
                                     package=package, state=str(self.root))
        self.assertIn("StartupWMClass=" + identity + "\n", desktop.render_entry(fields))
        self.assertEqual(self.publish(fields), 1)

    def test_missing_native_core_does_not_remove_registrations(self):
        fields = desktop.entry_fields("asgard-org.example.game", "Game", "/app run",
                                     package="org.example.game", state=str(self.root))
        self.assertEqual(self.publish(fields), 1)
        path = self.apps / "asgard-org.example.game.desktop"
        contents = path.read_bytes()
        with patch.object(desktop, "registry", return_value=None), \
                patch.object(desktop, "applications_dir", return_value=self.apps):
            self.assertEqual(desktop.sync(self.root, []), ([], []))
            self.assertIsNone(desktop.write_entry({"package": "org.example.missing"}, self.root))
        self.assertEqual(path.read_bytes(), contents)
        self.assertFalse((self.apps / "asgard-org.example.missing.desktop").exists())

    def test_bad_identity_or_exec_does_not_create_a_file(self):
        for identity, command in (("../Desktop", "/usr/bin/false"), (BARE, "/app\nHidden=true")):
            with self.subTest(identity=identity, command=command):
                fields = desktop.entry_fields(identity, "Test", command, visible=False)
                self.assertLess(self.publish(fields), 0)
        self.assertFalse(list(self.apps.iterdir()))

    @unittest.skipIf(os.geteuid() == 0, "bare registry does not write as root")
    def test_bare_record_is_hidden_create_only_and_leaves_the_icon_to_sdl(self):
        fields = desktop.entry_fields(BARE, "Binary", "/usr/bin/false", visible=False)
        self.assertEqual(self.publish(fields), 1)
        entry = self.apps / (BARE + ".desktop")
        text = entry.read_text()
        self.assertIn("NoDisplay=true\n", text)
        self.assertIn("X-Bifrost-BareIdentity=1\n", text)
        self.assertNotIn("Icon=", text)
        fields.name = b"Changed"
        self.assertEqual(self.publish(fields), 0)
        self.assertEqual(entry.read_text(), text)
        entry.unlink()
        document = self.root / "unrelated"
        document.write_text("keep me")
        entry.symlink_to(document)
        self.assertEqual(self.publish(fields), 0)
        self.assertTrue(entry.is_symlink())
        self.assertEqual(document.read_text(), "keep me")

    @unittest.skipIf(os.geteuid() == 0, "bare registry does not write as root")
    def test_bare_registration_requires_private_applications_dir(self):
        fields = desktop.entry_fields(BARE, "Binary", "/usr/bin/false", visible=False)
        other = self.root / "other"
        other.mkdir()
        self.apps.rmdir()
        self.apps.symlink_to(other, target_is_directory=True)
        self.assertLess(self.publish(fields), 0)
        self.assertFalse(list(other.iterdir()))
        self.apps.unlink()
        self.root.chmod(0o777)
        self.addCleanup(self.root.chmod, 0o700)
        self.assertLess(self.publish(fields), 0)
        self.assertFalse(self.apps.exists())

    @unittest.skipIf(os.geteuid() == 0, "bare registry does not write as root")
    def test_bare_growth_limit_leaves_existing_entries_untouched(self):
        for index in range(128):
            (self.apps / f"org.bifrostemu.Bare.p{index:032x}.desktop").write_text("existing")
        fields = desktop.entry_fields(BARE, "Binary", "/usr/bin/false", visible=False)
        self.assertEqual(self.publish(fields), 0)
        self.assertEqual(len(list(self.apps.iterdir())), 128)
        self.assertFalse((self.apps / (BARE + ".desktop")).exists())


if __name__ == "__main__":
    unittest.main()
