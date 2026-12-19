"""Exercise the real Make link and preflight with an isolated two-object program."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]


@unittest.skipUnless(all(map(shutil.which, ("git", "make", "g++"))), "needs Git, Make and g++")
class CheckoutBuildTests(unittest.TestCase):
    def setUp(self):
        temporary = self.enterContext(tempfile.TemporaryDirectory())
        self.root = Path(temporary)
        for name in ("Makefile", "External/frostjit/frostjit.mk", "Scripts/Setup/checkout_build.py"):
            dest = self.root / name
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(ROOT / name, dest)
        (self.root / "External/frostjit/Source/FrostCPU").mkdir(parents=True)
        self.main = self.root / "Source/Main.cpp"
        self.part = self.root / "Source/Part.cpp"
        desktop = self.root / "Source/System/Graphics/Display/DesktopRegistry.cpp"
        desktop.parent.mkdir(parents=True)
        desktop.write_text("void desktop_fixture() {}\n")
        desktop.with_suffix(".hpp").touch()
        self.main.write_text("extern int value(); int main() { return value(); }\n")
        self.part.write_text("int value() { return 11; }\n")
        self.build = self.root / "build/release-sdl0-gl0"
        self.executable = self.build / "bifrost-emu"
        self.git("init")
        self.git("add", "Source", "Makefile", "External")
        self.git("commit", "-m", "fixture")
        self.make("-j2", "all")

    def run_command(self, *args, check=True):
        return subprocess.run(args, cwd=self.root, text=True, capture_output=True, check=check)

    def git(self, *args):
        return self.run_command("git", "-c", "user.name=Fixture", "-c", "user.email=fixture@example.test",
                                "-c", "commit.gpgsign=false", *args)

    def make(self, *args, check=True):
        return self.run_command("make", "USE_SDL2=0", "USE_SDL3=0", "USE_THUNK_GL=0", "USE_MEDIA=0", *args,
                                check=check)

    def backdate_change(self):
        mtime = (self.build / "Source/Part.o").stat().st_mtime_ns
        self.part.write_text("int value() { return 22; }\n")
        os.utime(self.part, ns=(mtime, mtime))
        self.git("commit", "-am", "changed without newer mtime or version")

    def test_relink_without_compilation_cannot_certify_preserved_mtime_edit(self):
        self.backdate_change()
        old_object = (self.build / "Source/Part.o").stat().st_mtime_ns
        old_link = self.executable.stat().st_mtime_ns
        (self.build / ".source-list").touch()
        self.make("all")
        self.assertGreater(self.executable.stat().st_mtime_ns, old_link)
        self.assertEqual((self.build / "Source/Part.o").stat().st_mtime_ns, old_object)
        self.assertEqual(self.run_command("./bifrost-emu", check=False).returncode, 11)
        report = self.make("install-check", check=False)
        self.assertNotEqual(report.returncode, 0)
        self.assertIn("different recorded source files", report.stderr)
        self.make("-B", "-j2", "all")
        self.assertEqual(self.run_command("./bifrost-emu", check=False).returncode, 22)
        self.assertNotIn("existing bifrost-emu", self.make("install-check").stderr)

    def test_partial_rebuild_does_not_certify_a_backdated_other_input(self):
        self.backdate_change()
        self.main.write_text("extern int value(); int main() { return value() + 1; }\n")
        self.make("all")
        self.assertEqual(self.run_command("./bifrost-emu", check=False).returncode, 12)
        report = self.make("install-check", "INSTALL_EXISTING=1")
        self.assertIn("could not be verified", report.stderr)
        (self.build / ".source-list").touch()
        self.make("all")  # another link cannot turn an unverifiable build into a match
        self.assertIn("could not be verified", self.make("install-check", "INSTALL_EXISTING=1").stderr)

    def test_only_plausible_untracked_build_files_count(self):
        (self.root / "unrelated.cpp").touch()
        (self.root / "Source/notes.md").touch()
        self.assertNotIn("existing bifrost-emu", self.make("install-check").stderr)
        (self.root / "Source/Added.cpp").write_text("int additional() { return 9; }\n")
        report = self.make("install-check", check=False)
        self.assertNotEqual(report.returncode, 0)
        self.assertIn("different recorded source files", report.stderr)
        reuse = self.make("install-check", "INSTALL_EXISTING=1")
        self.assertIn("different recorded source files", reuse.stderr)


if __name__ == "__main__":
    unittest.main()
