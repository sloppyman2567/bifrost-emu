"""Offline tests of the explicit Steam shortcut handoff, not the Steam client."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import json
import os
import shlex
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
from urllib.parse import unquote

import android_paths
from android_processes import drop_foreign_preloads
import android_steam

ROOT = Path(__file__).resolve().parents[2]


class SteamTargetTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix=".asgard-steam-test-", dir=Path.home())
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        # A user namespace can expose system root and /home as the overflow UID. Supply
        # normal ownership for these test ancestors only; modes, symlinks and the real
        # test directories still go through the production checks.
        lstat = Path.lstat
        def test_lstat(path):
            info = lstat(path)
            if path in (Path("/"), Path("/home")) and info.st_uid == 65534:
                fields = list(info)
                fields[4] = 0
                return os.stat_result(fields)
            return info
        owners = patch.object(Path, "lstat", test_lstat)
        owners.start()
        self.addCleanup(owners.stop)
        self.home = self.root / "Home"
        self.home.mkdir()
        self.data = self.home / "Data 'quoted$'"
        self.state = self.home / "Library 'space $'"
        self.state.mkdir()
        self.env = dict(os.environ, HOME=str(self.home), XDG_DATA_HOME=str(self.data),
                        BIFROST_NO_PAIRING_WARNING="1")
        mock = patch.dict(os.environ, self.env, clear=True)
        mock.start()
        self.addCleanup(mock.stop)
        self.emu = self.home / "custom bifrost 'emu$'"
        self.emu.write_text("#!/bin/sh\nexit 97\n")
        self.emu.chmod(0o700)
        self.game = {"package": "org.example.game", "launcher": "managed_activity"}
        self.checkout = self.root / "source 'checkout$'"
        script = self.checkout / "Scripts/Android/asgard.py"
        script.parent.mkdir(parents=True)
        script.write_text("import json,sys\nprint(json.dumps(sys.argv[1:]))\n")

    def target(self, app=None):
        with patch.object(android_paths, "ROOT", self.checkout):
            return android_steam.prepare_target(self.state, self.emu, app)

    def argv(self, target):
        return json.loads(subprocess.check_output([str(target)], cwd=self.root, env=self.env, text=True))

    def test_only_steamos_id_is_detected(self):
        for release, expected in [
            ({"ID": "steamos", "ID_LIKE": "arch"}, True),
            ({"ID": "bazzite", "ID_LIKE": "steamos"}, False),
            ({"ID": "cachyos", "PRETTY_NAME": "SteamOS test"}, False),
            ({}, False),
        ]:
            with patch.object(android_steam.platform, "freedesktop_os_release", return_value=release):
                self.assertEqual(android_steam.is_steamos(), expected)
        with patch.object(android_steam.platform, "freedesktop_os_release", side_effect=FileNotFoundError):
            self.assertFalse(android_steam.is_steamos())

    def test_two_targets_keep_explicit_library_and_emulator_and_launch_in_foreground(self):
        library, game = self.target(), self.target(self.game)
        common = ["--state-root", str(self.state), "--emu", str(self.emu)]
        self.assertEqual(self.argv(library), [*common, "launcher"])
        self.assertEqual(self.argv(game), [*common, "run", self.game["package"]])
        self.assertFalse(library == game)
        self.assertTrue(os.access(game, os.X_OK))
        self.assertEqual(game.stat().st_mode & 0o777, 0o700)

    def test_repeat_and_concurrent_creation_reuses_exact_file(self):
        with patch.object(android_paths, "ROOT", self.checkout):
            with ThreadPoolExecutor(max_workers=6) as jobs:
                paths = list(jobs.map(lambda _: android_steam.prepare_target(self.state, self.emu, self.game), range(12)))
        self.assertEqual(len(set(paths)), 1)
        p = paths[0]
        first = p.stat()
        self.assertEqual(self.target(self.game), p)
        self.assertEqual((p.stat().st_ino, p.stat().st_mtime_ns), (first.st_ino, first.st_mtime_ns))
        self.assertEqual(list(p.parent.iterdir()), [p])

    def test_distinct_game_library_and_emulator_dont_retarget_other_shortcuts(self):
        first = self.target(self.game)
        before = first.read_bytes()
        second = self.target(dict(self.game, package="org.example.second"))
        with patch.object(android_paths, "ROOT", self.checkout):
            another_state = self.home / "Another library"
            third = android_steam.prepare_target(another_state, self.emu, self.game)
            new_emu = self.emu.with_name("other bifrost")
            new_emu.write_bytes(self.emu.read_bytes())
            new_emu.chmod(0o700)
            fourth = android_steam.prepare_target(self.state, new_emu, self.game)
        self.assertEqual(len({first, second, third, fourth}), 4)
        self.assertEqual(first.read_bytes(), before)

    def test_missing_client_gives_guidance_and_multiple_profiles_are_not_touched(self):
        profiles = self.home / ".local/share/Steam/userdata"
        snapshots = {}
        for number in ("19", "35"):
            profile = profiles / number / "config"
            profile.mkdir(parents=True)
            vdf = profile / "shortcuts.vdf"
            vdf.write_bytes(b"untouched " + number.encode())
            snapshots[vdf] = vdf.read_bytes()
        with patch.object(android_steam.shutil, "which", return_value=None), patch.object(Path, "is_file", return_value=False):
            self.assertFalse(android_steam.steam_available())
        path = self.target()
        with patch.object(android_steam, "steam_available", return_value=False):
            text = android_steam.instructions(path, steamos=True)
        self.assertIn("Steam wasn't found", text)
        self.assertIn("Switch to Desktop", text)
        self.assertIn("the account you want", text)
        self.assertNotIn("Switch to Desktop", android_steam.instructions(self.target(), steamos=False, has_steam=True))
        self.assertEqual({p: p.read_bytes() for p in profiles.rglob("shortcuts.vdf")}, snapshots)

    def test_steam_gets_the_file_by_its_own_link(self):
        tools, request = self.home / "tools", self.home / "request"
        tools.mkdir()
        command = tools / "steam"
        path = self.target()
        with patch.dict(os.environ, PATH=str(tools)):
            self.assertIsNone(android_steam.add_command(path))
            with self.assertRaises(ValueError):
                android_steam.add_to_steam(path, request=request)
            self.assertFalse(request.exists())
            command.write_text("#!/bin/sh\n")
            command.chmod(0o700)
            start = Mock(side_effect=lambda *args, **options: self.assertTrue(request.exists()))  # before Steam looks for it
            for _ in range(2):  # Steam may leave the request behind
                android_steam.add_to_steam(path, popen=start, request=request)
            program, link = start.call_args.args[0]
            self.assertEqual(program, str(command))
            self.assertRegex(link, r"^steam://addnonsteamgame/%2F[A-Za-z0-9%._~-]+$")
            self.assertEqual(unquote(link.removeprefix("steam://addnonsteamgame/")), str(path))
            self.assertTrue(start.call_args.kwargs["start_new_session"])  # Steam outlives the library
            request.unlink()
            request.symlink_to(self.emu)
            with self.assertRaises(OSError):
                android_steam.add_to_steam(path, popen=start, request=request)

    def test_only_a_preload_of_another_word_size_is_dropped(self):
        wide, narrow = self.home / "overlay64.so", self.home / "overlay32.so"
        wide.write_bytes(b"\x7fELF\x02rest")
        narrow.write_bytes(b"\x7fELF\x01rest")
        for given, left in ((f"{narrow}:{wide}", str(wide)), (f"{wide} {narrow}", str(wide)), (str(narrow), None),
                            (f"libplain.so:{narrow}:/missing.so", "libplain.so:/missing.so"), (f"{wide} libplain.so", f"{wide} libplain.so")):
            environment = {"LD_PRELOAD": given}
            drop_foreign_preloads(environment)
            self.assertEqual(environment.get("LD_PRELOAD"), left)
        environment = {}
        drop_foreign_preloads(environment)
        self.assertEqual(environment, {})

    def test_existing_foreign_file_and_symlink_are_not_replaced(self):
        target = self.target()
        target.write_text("owned by something else")
        with self.assertRaisesRegex(ValueError, "different file"):
            self.target()
        self.assertEqual(target.read_text(), "owned by something else")
        target.unlink()
        foreign = self.home / "foreign"
        foreign.write_text("owned by something else")
        target.symlink_to(foreign)
        with self.assertRaisesRegex(ValueError, "different file"):
            self.target()
        self.assertTrue(target.is_symlink())
        self.assertEqual(foreign.read_text(), "owned by something else")

    def test_private_destination_under_shared_writable_parent_is_refused(self):
        shared = self.home / "shared"
        shared.mkdir(mode=0o700)
        shared.chmod(0o777)
        private = shared / "private"
        private.mkdir(mode=0o700)
        with patch.dict(os.environ, {"XDG_DATA_HOME": str(private)}):
            with self.assertRaisesRegex(ValueError, "shared writable parents"):
                self.target()
        self.assertEqual(list(private.iterdir()), [])

    def test_symlinked_xdg_parent_is_refused_before_mkdir(self):
        redirect = self.home / "redirect"
        private = self.home / "private"
        private.mkdir(mode=0o700)
        redirect.symlink_to(private, target_is_directory=True)
        with patch.dict(os.environ, {"XDG_DATA_HOME": str(redirect / "nested")}):
            with self.assertRaisesRegex(ValueError, "without symlinks"):
                self.target()
        self.assertEqual(list(private.iterdir()), [])

    def test_private_looking_foreign_owned_parent_is_refused(self):
        foreign = self.home / "foreign"
        foreign.mkdir(mode=0o700)
        lstat = Path.lstat
        def foreign_lstat(path):
            info = lstat(path)
            if path == foreign:
                fields = list(info)
                fields[4] = os.getuid() + 1
                return os.stat_result(fields)
            return info
        with (patch.object(Path, "lstat", foreign_lstat),
              patch.dict(os.environ, {"XDG_DATA_HOME": str(foreign / "nested")})):
            with self.assertRaisesRegex(ValueError, "Refusing to write"):
                self.target()
        self.assertEqual(list(foreign.iterdir()), [])

    def test_steam_presence_ignores_an_unreadable_export(self):
        with (patch.object(android_steam.shutil, "which", return_value=None),
              patch.object(Path, "is_file", side_effect=[PermissionError("unreadable"), True]) as probe):
            self.assertTrue(android_steam.steam_available())
            self.assertEqual(probe.call_count, 2)
        with (patch.object(android_steam.shutil, "which", side_effect=OSError("no access")),
              patch.object(Path, "is_file", side_effect=PermissionError("unreadable")) as probe):
            self.assertFalse(android_steam.steam_available())
            self.assertEqual(probe.call_count, 3)

    def test_symlink_destination_directory_is_refused(self):
        home = android_paths.data_home()
        home.mkdir(parents=True)
        foreign = self.home / "foreign"
        foreign.mkdir()
        (home / "steam-shortcuts").symlink_to(foreign, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "Refusing to write"):
            self.target()
        self.assertEqual(list(foreign.iterdir()), [])

    def test_emulator_symlink_survives_a_replacement(self):
        link = self.home / "installed-bifrost"
        link.symlink_to(self.emu)
        with patch.object(android_paths, "ROOT", self.checkout):
            target = android_steam.prepare_target(self.state, link)
            replacement = self.emu.with_name("new emulator")
            replacement.write_bytes(self.emu.read_bytes())
            replacement.chmod(0o700)
            link.unlink()
            link.symlink_to(replacement)
            self.assertEqual(android_steam.prepare_target(self.state, link), target)
        self.assertEqual(self.argv(target), ["--state-root", str(self.state), "--emu", str(link), "launcher"])

    def test_missing_emulator_and_system_apps_dont_create_a_target(self):
        with self.assertRaisesRegex(ValueError, "launchable game"):
            self.target(dict(self.game, system=True))
        self.emu.unlink()
        with self.assertRaisesRegex(ValueError, "configured Bifrost"):
            self.target()
        self.assertFalse(android_paths.data_home().exists())

    def test_installed_wrapper_uses_the_bundled_interpreter_and_configured_emu(self):
        prefix = self.home / "install prefix"
        installed = prefix / "share/bifrost/asgard"
        script = installed / "Scripts/Android/asgard.py"
        script.parent.mkdir(parents=True)
        script.write_text("import json,os,sys\nprint(json.dumps([os.environ['BUNDLED_PYTHON'],*sys.argv[1:]]))\n")
        (installed / android_paths.MARKER).write_text("{}")
        runtime = installed.parent / "runtime/python/bin/python3"
        runtime.parent.mkdir(parents=True)
        runtime.write_text("#!/bin/sh\nexport BUNDLED_PYTHON=yes\nexec " +
                           shlex.quote(sys.executable) + ' "$@"\n')
        runtime.chmod(0o700)
        spec = importlib.util.spec_from_file_location("install_asgard_test", ROOT / "Scripts/Setup/install-asgard.py")
        install = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(install)
        wrapper = install.write_wrapper(prefix)
        with patch.object(android_paths, "ROOT", installed):
            target = android_steam.prepare_target(self.state, self.emu)
            self.assertEqual(android_steam.launcher_argv(), [str(wrapper)])
        self.assertEqual(self.argv(target), ["yes", "--state-root", str(self.state), "--emu", str(self.emu), "launcher"])

    def test_cli_uses_the_selected_app_not_other_profiles(self):
        for name, label in [("org.example.game", "Example Game"), ("org.example.other", "Other Game")]:
            directory = self.state / name
            directory.mkdir()
            (directory / "package.json").write_text(json.dumps({
                "package": name, "label": label, "version_code": 1, "launcher": {"kind": "managed_activity"},
            }))
        import android_package
        import asgard
        command = ["asgard", "--state-root", str(self.state), "--emu", str(self.emu), "steam-target"]

        def direct_exec(executable, argv):
            # Follow the real CLI's dispatch without a second interpreter losing the
            # test-only lstat root mapping. Never start the guest or Steam.
            self.assertEqual(executable, sys.executable)
            self.assertEqual(Path(argv[1]).name, "android_package.py")
            with patch.object(sys, "argv", argv[1:]):
                raise SystemExit(android_package.main())

        def run(name):
            out, err = io.StringIO(), io.StringIO()
            with (patch.object(sys, "argv", [*command, name]), patch.object(os, "execv", side_effect=direct_exec),
                  redirect_stdout(out), redirect_stderr(err), self.assertRaises(SystemExit) as done):
                asgard.main()
            return done.exception.code, out.getvalue(), err.getvalue()

        status, out, err = run("Example Game")
        self.assertEqual(status, 0, err)
        target = Path(out.splitlines()[0].removeprefix("Launch target: "))
        self.assertTrue(target.is_file())
        self.assertIn(self.game["package"], target.name)
        self.assertIn("run org.example.game", target.read_text())
        self.assertIn(shlex.quote(str(self.emu)), target.read_text())
        profiles = list((android_paths.data_home() / "steam-shortcuts").glob("*/*.sh"))
        self.assertEqual(profiles, [target])
        status, out, err = run("Example")
        self.assertEqual(status, 1)
        self.assertFalse(out)
        self.assertIn("matches more than one app", err)
        self.assertEqual(list((android_paths.data_home() / "steam-shortcuts").glob("*/*.sh")), [target])



class SteamMenuTests(unittest.TestCase):
    def test_only_steamos_shows_shortcut_actions_and_generation_is_explicit(self):
        os.environ.setdefault("QT_QPA_PLATFORM", "offscreen")
        try:
            from qt_binding.QtCore import QSettings
            from qt_binding.QtGui import QFont, QPalette
            from qt_binding.QtWidgets import QApplication
        except ImportError as error:
            self.skipTest(str(error))
        import android_launcher
        gui = QApplication.instance() or QApplication([])
        with tempfile.TemporaryDirectory(prefix="asgard-steam-menu-") as location:
            root = Path(location)
            emu = root / "bifrost-emu"
            emu.write_text("#!/bin/sh\nexit 96\n")
            emu.chmod(0o700)
            for steamos in (False, True):
                settings = QSettings(str(root / "settings.ini"), QSettings.Format.IniFormat)
                settings.setValue("layout", "desktop")
                font, palette = QFont(gui.font()), QPalette(gui.palette())
                with patch.object(android_steam, "is_steamos", return_value=steamos):
                    window = android_launcher.build(root, gui, settings, pads=False, emu=emu)
                try:
                    self.assertEqual(window.steam_button is not None, steamos)
                    if steamos:
                        window.showNormal()
                        window.resize(2400, 900)  # room for every button; a narrow window leaves this one to the Library menu
                        window.set_big(True)
                        self.assertTrue(window.steam_button.isHidden())
                        window.set_big(False)
                        gui.processEvents()
                        self.assertFalse(window.steam_button.isHidden())
                    game = {"package": "org.example.game", "label": "Example Game", "launcher": "managed_activity",
                            "session": {"state": "not_running"}}
                    self.assertEqual("Steam shortcut…" in [a.text() for a in window.build_menu(game).actions()], steamos)
                    self.assertEqual("Steam shortcut…" in [row[0] for row in window.menu_entries(game)], steamos)
                    with (patch.object(window, "show_sheet") as sheet,
                          patch.object(android_steam, "prepare_target", return_value=root / "target") as prepare):
                        window.launcher_menu()
                        rows = sheet.call_args.args[1]
                        self.assertEqual(any(row[0] == "Steam shortcut…" for row in rows), steamos)
                        prepare.assert_not_called()
                        if steamos:
                            next(row[1] for row in rows if row[0] == "Steam shortcut…")()
                            prepare.assert_called_once_with(root, emu, None)
                            self.assertEqual(sheet.call_args.args[0], "Add to the Steam library")
                            with patch.object(android_steam, "add_command", return_value=["add"]), \
                                 patch.object(android_steam, "add_to_steam") as add:
                                window.prepare_steam()
                                add.assert_not_called()  # opening the sheet adds nothing
                                next(row[1] for row in sheet.call_args.args[1] if row[0] == "Add to Steam")()
                                add.assert_called_once_with(root / "target")
                            with patch.object(android_steam, "add_command", return_value=None), \
                                 patch.object(android_steam, "instructions", side_effect=PermissionError("unreadable")):
                                window.prepare_steam()
                            self.assertEqual(sheet.call_args.args[0], "Couldn't prepare the Steam shortcut")
                finally:
                    window.close()
                    gui.setFont(font); gui.setPalette(palette)
                    gui.processEvents()


if __name__ == "__main__":
    unittest.main()
