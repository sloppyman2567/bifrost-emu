#!/usr/bin/env python3
"""The installer AppImage names the steps it takes, and only those: an update that keeps its Android files lists no Android
step. These run Tools/AppImage/installer.py's install over a small stand-in payload whose setup scripts say, through the
real download_progress.announce, what the stand-in "does"."""
import importlib.util
import os
from pathlib import Path
import shutil
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("appimage_installer", ROOT / "Tools/AppImage/installer.py")
installer = importlib.util.module_from_spec(spec)
spec.loader.exec_module(installer)

ASGARD = "Asgard (Android app library)"
ANDROID = ["Downloading Android (342 MB)", "Unpacking Android"]
FRAMEWORK = f"""import pathlib, sys
from download_progress import announce
tree = pathlib.Path("build/android-framework/rootfs")
if not tree.is_dir() or (tree / "obsolete").exists():
    for title in {ANDROID!r}: announce(title)
    print("a detail for the log")
    tree.mkdir(parents=True, exist_ok=True)
    (tree / "obsolete").unlink(missing_ok=True)
"""
INSTALL = """import pathlib, shutil, sys
tree = pathlib.Path(sys.argv[2]) / "share/bifrost/asgard"
shutil.copytree("build", tree / "build", dirs_exist_ok=True)
(tree / ".asgard-install").write_text("{}")
"""


class InstallerStepTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.prefix, app = self.root / "prefix", self.root / "app"
        files = {"payload/bin/bifrost-emu": "", "payload/bin/bifrost-app": "", "payload/lib/bifrost/library.so": "",
                 "payload/linux-setup/setup.sh": "", "runtime/java/release": "", "runtime/tools/bin/debugfs": "",
                 "licenses/README.txt": "", "licenses/common-licenses/GPL-3": "", "bifrost-emu-icon.svg": "", "payload/asgard/Scripts/Android/asgard-icon.svg": "<svg/>",
                 "payload/asgard/Tools/Android/android_framework.py": FRAMEWORK,
                 "payload/asgard/Tools/Android/android_art.py": "", "payload/asgard/Tools/Android/android_microg.py": "",
                 "payload/asgard/Scripts/Setup/install-asgard.py": INSTALL}
        for name, text in files.items():
            (app / name).parent.mkdir(parents=True, exist_ok=True)
            (app / name).write_text(text)
        shutil.copy(ROOT / "Tools/Android/download_progress.py", app / "payload/asgard/Tools/Android")
        (app / "runtime/python/bin").mkdir(parents=True)
        (app / "runtime/python/bin/python3").symlink_to(sys.executable)
        for change in (patch.multiple(installer, APPDIR=app, PAYLOAD=app / "payload", RUNTIME=app / "runtime",
                                      BUILD={"version": "2.0.0", "runtime": "one"}),
                       patch.dict(os.environ, {"XDG_CACHE_HOME": str(self.root / "cache"),
                                               "XDG_DATA_HOME": str(self.root / "data")})):
            change.start()
            self.addCleanup(change.stop)

    def install(self):
        steps, self.log = installer.StepList(), []
        installer.Installer(self.prefix, True, log=self.log.append, phase=steps.begin).install()
        return [*steps.finished, steps.current]

    def test_a_first_install_lists_what_it_does(self):
        self.assertEqual(self.install(), ["Installing Bifrost", "Copying Python, Java and the setup tools",
                                          "Copying Asgard's setup files", *ANDROID, f"Installing {ASGARD}"])
        self.assertIn("a detail for the log", self.log)

    def test_the_licenses_follow_the_install_and_leave_with_it(self):
        self.install()
        licenses = self.prefix / installer.LICENSES
        self.assertTrue((licenses / "common-licenses/GPL-3").is_file())
        (licenses / "of-an-older-version.txt").touch()
        self.install()                                              # an update with an unchanged runtime brings its own set
        self.assertEqual(sorted(path.name for path in licenses.iterdir()), ["README.txt", "common-licenses"])
        shutil.rmtree(self.prefix / "share/bifrost/asgard")         # the real install-asgard.py removes it
        installer.Installer(self.prefix, True, log=self.log.append).uninstall()
        self.assertFalse(licenses.exists())

    def test_the_menu_entry_has_asgards_name_and_icon_and_leaves_with_it(self):
        entry, icons = self.root / "data/applications" / installer.ENTRY, self.prefix / installer.ICONS
        icons.mkdir(parents=True); (icons / "bifrost-emu.svg").touch()          # what versions before 2.6.0 used
        self.install()
        lines = entry.read_text().splitlines()
        self.assertIn("Name=Asgard", lines)
        self.assertIn(f"Icon={icons / 'bifrost-asgard.svg'}", lines)
        self.assertEqual([path.name for path in icons.iterdir()], ["bifrost-asgard.svg"])
        shutil.rmtree(self.prefix / "share/bifrost/asgard")         # the real install-asgard.py removes it
        installer.Installer(self.prefix, True, log=self.log.append).uninstall()
        self.assertEqual((entry.exists(), list(icons.iterdir())), (False, []))

    def test_an_update_names_android_only_when_its_files_change(self):
        self.install()
        self.assertEqual(self.install(), ["Updating Bifrost", f"Updating {ASGARD}"])
        (self.prefix / "share/bifrost/asgard/build/android-framework/rootfs/obsolete").touch()
        self.assertEqual(self.install(), ["Updating Bifrost", *ANDROID, f"Updating {ASGARD}"])

    def test_the_list_marks_what_is_done_and_where_it_stopped(self):
        steps = installer.StepList()
        self.assertEqual(steps.text(failed=True), "")
        for title in ("Installing Bifrost", "Unpacking Android"):
            steps.begin(title)
        self.assertEqual(steps.text(), "\u2713  Installing Bifrost")
        self.assertEqual(steps.text(failed=True), "\u2713  Installing Bifrost\n\u2715  Unpacking Android")


if __name__ == "__main__":
    unittest.main()
