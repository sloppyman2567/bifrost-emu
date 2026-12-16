"""No desktop or user-session changes are needed for these launcher tests."""
from contextlib import redirect_stderr, redirect_stdout
import importlib.util
import io
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / "Setup" / "bifrost-app.py"
SPEC = importlib.util.spec_from_file_location("bifrost_app", SCRIPT)
APP = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(APP)
ID = "org.bifrostemu.Linux.TestApp"


class IdentityTest(unittest.TestCase):
    def test_id_validation(self):
        for value in (ID, "org.example.foo-bar", "org.example._24"):
            self.assertEqual(APP.desktop_id(value), value)
        for value in ("app", "org..app", "org.10.app", "../app", "org.a/b",
                      "org.a\nID=foo", "org.a" + "-" * 80):
            with self.subTest(value=value), self.assertRaises(APP.argparse.ArgumentTypeError):
                APP.desktop_id(value)

    def test_renderer_accepts_the_same_dotted_id_edges_as_the_frontend(self):
        for value in ("_local.Browser", "_local._24", "org.example.foo-bar", "x." + "a" * 198,
                      "foo.a" + "-" * 48 + "bar"):
            with self.subTest(value=value), redirect_stdout(io.StringIO()) as written:
                self.assertEqual(APP.desktop_id(value), value)
                result = APP.main(["desktop", "--id", value, "--name", "App", "--", "/example/guest"])
                self.assertEqual(result, 0)
                self.assertIn("StartupWMClass=" + value + "\n", written.getvalue())

    def test_env_is_app_local_and_preserves_overrides(self):
        base = {"SDL_VIDEO_WAYLAND_WMCLASS": "org.example.Existing", "PATH": "/usr/bin",
                "SDL_VIDEO_X11_WMCLASS": ""}
        env = APP.window_environment(ID, base)
        self.assertEqual(env, {"SDL_APP_ID": ID, "SDL_VIDEO_X11_WMCLASS": ID,
                               "SDL_VIDEO_WAYLAND_WMCLASS": "org.example.Existing", "PATH": "/usr/bin"})
        self.assertNotIn("SDL_APP_ID", base)
        self.assertEqual(base["SDL_VIDEO_X11_WMCLASS"], "")

    def test_entry_and_arguments(self):
        with redirect_stdout(io.StringIO()) as out, patch.object(APP, "enter_app_scope") as scope:
            self.assertEqual(APP.main(["desktop", "--id", ID, "--name", "Test Name\nNoDisplay=false",
                                       "--icon", "/tmp/a b.svg", "--no-display", "--cwd", "/tmp/a b",
                                       "--emulator", "/tmp/emulator binary", "--", "--no-jit",
                                       "/tmp/test app", "100% success"]), 0)
        scope.assert_not_called()
        text = out.getvalue()
        self.assertIn("Name=Test Name NoDisplay=false\n", text)
        self.assertIn("StartupWMClass=" + ID + "\n", text)
        self.assertIn('"/tmp/emulator binary" --cwd "/tmp/a b" -- --no-jit "/tmp/test app" "100%% success"', text)
        self.assertIn("NoDisplay=true\n", text)
        self.assertIn("Icon=/tmp/a b.svg\n", text)
        validator = shutil.which("desktop-file-validate")
        if validator:
            with tempfile.TemporaryDirectory() as temp:
                entry = Path(temp) / (ID + ".desktop")
                entry.write_text(text)
                subprocess.run((validator, str(entry)), check=True)

    def test_invalid_command_cannot_add_entry_lines(self):
        with redirect_stdout(io.StringIO()) as out, redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            APP.main(["desktop", "--id", ID, "--name", "Test", "--", "/tmp/app\nIcon=other"])
        self.assertEqual(out.getvalue(), "")

    def test_user_bus_must_have_a_visible_peer(self):
        with tempfile.TemporaryDirectory() as temp, socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as peer:
            bus = str(Path(temp) / "bus")
            peer.bind(bus)
            peer.listen()
            self.assertTrue(APP.local_user_bus({"XDG_RUNTIME_DIR": temp}))
            self.assertTrue(APP.local_user_bus({"DBUS_SESSION_BUS_ADDRESS": "unix:path=" + bus}))
            self.assertFalse(APP.local_user_bus({"DBUS_SESSION_BUS_ADDRESS": "tcp:host=127.0.0.1"}))
            with patch.object(APP.os, "readlink", side_effect=["pid:[123]", "pid:[456]"]):
                self.assertFalse(APP.local_user_bus({"XDG_RUNTIME_DIR": temp}))
            with patch.object(APP.struct, "unpack", return_value=(0, os.geteuid(), 0)):
                self.assertFalse(APP.local_user_bus({"XDG_RUNTIME_DIR": temp}))

    def test_exec_keeps_one_process_and_uses_same_app_id(self):
        calls = []
        with patch.object(APP.os.path, "isfile", return_value=True), patch.object(APP.os, "access", return_value=True), \
             patch.object(APP.os, "chdir", side_effect=lambda cwd: calls.append(("cwd", cwd))), \
             patch.object(APP, "enter_app_scope", side_effect=lambda app_id, token: calls.append(("scope", app_id))), \
             patch.object(APP, "own_cgroup", return_value="/app.slice/app-org.example.Terminal-aaa.scope"), \
             patch.object(APP, "local_user_bus", return_value=True), \
             patch.object(APP.os, "execve", side_effect=lambda cmd, argv, env:
                          calls.append(("exec", cmd, argv, env["SDL_APP_ID"]))), \
             patch.dict(APP.os.environ, {}, clear=True):
            APP.main(["run", "--id", ID, "--emulator", "/tmp/bifrost-emu", "--cwd", "/tmp/working",
                      "--", "--jit", "/tmp/guest name", "argument"])
        self.assertEqual(calls, [("cwd", "/tmp/working"), ("scope", ID),
                                 ("exec", "/tmp/bifrost-emu",
                                  ["/tmp/bifrost-emu", "--jit", "/tmp/guest name", "argument"], ID)])

    def test_installed_command_pairs_with_its_own_emulator(self):
        with tempfile.TemporaryDirectory(prefix="bifrost installed ") as temp:
            prefix = Path(temp) / "prefix"
            bindir = prefix / "bin"
            setup = prefix / "share/bifrost/setup"
            subprocess.run(["make", "-s", "install-linux-app", "USE_SDL2=0", "USE_THUNK_GL=0",
                            f"ROOTFS_SETUP_DIR={setup}", f"LINUX_APP_BIN_DIR={bindir}"],
                           cwd=SCRIPT.parents[2], check=True)
            library = prefix / "lib/bifrost/libbifrost-desktop.so"
            library.parent.mkdir(parents=True)
            shutil.copyfile(SCRIPT.parents[2] / library.name, library)
            command = bindir / "bifrost-app"
            emulator = bindir / "bifrost-emu"
            emulator.write_text('#!/bin/sh\nprintf "%s\\n" "$SDL_APP_ID" "$@"\n')
            emulator.chmod(0o755)
            self.assertEqual(subprocess.check_output(
                [command, "run", "--id", ID, "--", "--jit", "/example/app name"],
                cwd=temp, text=True, env={**os.environ, "DBUS_SESSION_BUS_ADDRESS":
                    "unix:path=" + str(Path(temp) / "no-live-bus")}).splitlines(), [ID, "--jit", "/example/app name"])
            result = subprocess.check_output(
                [command, "desktop", "--id", ID, "--name", "Linux Test", "--icon",
                 "applications-games", "--", "/example/app name"], cwd=temp, text=True)
            self.assertIn(f'Exec="{command}" run --id {ID} --emulator "{emulator}"', result)
            self.assertIn("Icon=applications-games\n", result)
            self.assertIn("StartupWMClass=" + ID + "\n", result)
            self.assertFalse((prefix / "share/applications").exists())

    def test_protected_cgroups_stay_where_they_are(self):
        from android_sessions import app_scope_name
        from_parent = app_scope_name("/user.slice/app.slice/app-org.kde.konsole-a.scope", ID, "test")
        self.assertEqual(from_parent, f"app-{ID}-test.scope")
        self.assertIsNone(app_scope_name(f"/user.slice/app.slice/{from_parent}", ID, "another"))
        self.assertIsNone(app_scope_name("/user.slice/user-1000.slice/transient-limited.scope", ID, "test"))


if __name__ == "__main__":
    unittest.main()
