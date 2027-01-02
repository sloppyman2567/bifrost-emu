#!/usr/bin/env python3
"""install-asgard.py: first install, incremental update, removal of stale files, read-only trees,
provisioning checks and the microG download.

Runs the installer from a small fake checkout (the script locates its root from its own path),
so it needs no Android provisioning and writes only to a temporary directory. It stays offline:
the fake checkout's android_microg.py is the real one with its pins and URL pointing at small
files in a local directory, so its real archive() "downloads" them through a file:// URL."""
import hashlib
import importlib.util
import json
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPOSITORY = Path(__file__).resolve().parents[2]
INSTALLER = REPOSITORY / "Scripts/Setup/install-asgard.py"
GMS, VENDING = "gms-test.apk", "vending-test.apk"
RELEASE = {GMS: b"microG services " * 8, VENDING: b"companion " * 5}


class AsgardInstallTests(unittest.TestCase):
    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="bifrost-asgard-install."))
        self.addCleanup(self.cleanup)
        self.checkout = self.work / "checkout"
        spec = {}
        for name in ("Scripts/Android/asgard.py", "Scripts/Android/test_skip.py", "Tools/Android/android_old.py",
                     "Tools/Android/helper.cpp", "Tools/android-tools/aapt2", "Tools/android-tools/apksigner.jar",
                     "Tools/android-runtime/rootfs/a", "Guest/Android/Managed/Launcher.java",
                     "Tests/Unit/android_bionic_start.S", "LICENSES/README.md",
                     "build/android-art/rootfs/apex/x", "build/android-art/rootfs/bifrost-art.json",
                     "build/android-adapters/adapters.json", "build/android-managed-launcher/classes.dex"):
            path = self.checkout / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("v1 " + name)
            spec[name] = path
        self.install_framework_tool()
        os.symlink("../lib64/libc.so", self.checkout / "build/android-framework/rootfs/system/bin/linker")
        (self.checkout / "build/android-art/rootfs/empty-dir").mkdir()
        # A read-only directory, as the framework image has.
        (self.checkout / "build/android-art/rootfs/apex").chmod(0o555)
        self.addCleanup(lambda: (self.checkout / "build/android-art/rootfs/apex").chmod(0o755))
        (self.checkout / "Scripts/Setup").mkdir(parents=True)
        shutil.copy2(INSTALLER, self.checkout / "Scripts/Setup/install-asgard.py")
        helper = INSTALLER.with_name("checkout_build.py")
        shutil.copy2(helper, self.checkout / "Scripts/Setup" / helper.name)
        for name in ("android_file_type.py", "android_desktop.py", "android_paths.py", "android_settings.py",
                     "android-package-icon.svg"):                # what makes the desktop files of an install
            shutil.copy2(REPOSITORY / "Scripts/Android" / name, self.checkout / "Scripts/Android" / name)
        self.prefix = self.work / "prefix"
        self.tree = self.prefix / "share/bifrost/asgard"
        self.microg = self.checkout / "build/microg"
        self.install_microg_tool()
        self.microg.mkdir(parents=True)
        for name, content in RELEASE.items():
            (self.microg / name).write_bytes(content)

    def install_microg_tool(self):
        """The real android_microg.py and its imports, pinned to the local release directory."""
        self.releases = self.work / "releases"
        self.releases.mkdir()
        for name, content in RELEASE.items():
            (self.releases / name).write_bytes(content)
        pins = {"com.google.android.gms": ("GmsCore", GMS, len(RELEASE[GMS]), hashlib.sha256(RELEASE[GMS]).hexdigest(), 19998),
                "com.android.vending": ("Phonesky", VENDING, len(RELEASE[VENDING]), hashlib.sha256(RELEASE[VENDING]).hexdigest(), 19999)}
        source = (REPOSITORY / "Tools/Android/android_microg.py").read_text()
        source, urls = re.subn(r"^URL = .*$", f"URL = {self.releases.as_uri() + '/'!r}", source, flags=re.M)
        source, packages = re.subn(r"^PACKAGES = \{.*?^\}$", f"PACKAGES = {pins!r}", source, flags=re.M | re.S)
        self.assertEqual((urls, packages), (1, 1))  # never reach the real URL
        self.tool = self.checkout / "Tools/Android/android_microg.py"
        self.tool.write_text(source)
        for name in ("android_media.py", "android_super.py", "download_progress.py"):
            shutil.copy2(REPOSITORY / "Tools/Android" / name, self.checkout / "Tools/Android" / name)

    def install_framework_tool(self):
        """The real android_framework.py and its imports, with a framework tree that is current for them: the
        manifest pins this version's in-place additions, whose files are placeholders (the check reads no contents)."""
        for name in ("android_framework.py", "android_art.py", "android_codecs.py", "android_guest_dependencies.py",
                     "android_media.py", "android_super.py", "download_progress.py", "file_digests.py"):
            shutil.copy2(REPOSITORY / "Tools/Android" / name, self.checkout / "Tools/Android" / name)
        launchers = self.checkout / "Guest/Android/Launchers"
        launchers.mkdir(parents=True)
        for name in ("codec2_store.c", "codec2_store.S", "media_resource.c", "media_log.c"):
            shutil.copy2(REPOSITORY / "Guest/Android/Launchers" / name, launchers / name)
        self.pins = json.loads(self.framework_tool(
            "print(json.dumps({'schema': f.SCHEMA, 'image': f.IMAGE_SHA256, 'codecs': c.fingerprint(), "
            "'files': f.in_place_inventory()}))").stdout)
        self.framework = self.checkout / "build/android-framework/rootfs"
        for name, value in self.pins["files"].items():
            path = self.framework / name
            path.parent.mkdir(parents=True, exist_ok=True)
            if "link" in value:
                os.symlink(value["link"], path)
            else:
                path.write_text("placeholder " + name)
        self.write_framework_manifest(self.pins["files"])

    def write_framework_manifest(self, files, fingerprint=None):
        (self.framework / "bifrost-framework.json").write_text(json.dumps(
            {"schema_version": self.pins["schema"], "image_sha256": self.pins["image"],
             "codecs": {"adapter_fingerprint": fingerprint or self.pins["codecs"]}, "files": files}))

    def framework_tool(self, code, root=None, expect=0):
        """Run `code` with android_framework (f) and android_codecs (c) imported from a checkout or an install."""
        result = subprocess.run([sys.executable, "-B", "-c", "import json, sys\nsys.path.insert(0, 'Tools/Android')\n"
                                 "import android_framework as f, android_codecs as c\n" + code],
                                cwd=root or self.checkout, capture_output=True, text=True)
        self.assertEqual(result.returncode, expect, result.stdout + result.stderr)
        return result

    def forbid_downloads(self):
        """Fail the run if the installer reaches archive() at all."""
        with self.tool.open("a") as stream:
            stream.write("\ndef archive(*args, **kwargs):\n    raise SystemExit('archive() was called')\n")

    def snapshot(self):
        """Every path under the test directory, to prove that a run changed nothing."""
        state = {}
        for directory, directories, files in os.walk(self.work):
            for name in directories + files:
                info = os.lstat(os.path.join(directory, name))
                state[os.path.join(directory, name)] = (info.st_mode, info.st_size, info.st_mtime_ns)
        return state

    def cleanup(self):
        for directory, _, _ in os.walk(self.work):
            os.chmod(directory, 0o755)
        shutil.rmtree(self.work, ignore_errors=True)

    def run_installer(self, *args, expect=0, env=None):
        """`env` overrides the environment; a value of None removes the variable (the test's own may come from make)."""
        environment = {name: value for name, value in {**os.environ, **(env or {})}.items() if value is not None}
        result = subprocess.run([sys.executable, str(self.checkout / "Scripts/Setup/install-asgard.py"),
                                 "--prefix", str(self.prefix), *args], capture_output=True, text=True, env=environment)
        self.assertEqual(result.returncode, expect, result.stdout + result.stderr)
        return result.stdout + result.stderr

    def test_first_install_copies_the_runtime_set_and_nothing_else(self):
        self.run_installer()
        self.assertEqual((self.tree / "Scripts/Android/asgard.py").read_text(), "v1 Scripts/Android/asgard.py")
        self.assertEqual(os.readlink(self.tree / "build/android-framework/rootfs/system/bin/linker"), "../lib64/libc.so")
        self.assertTrue((self.tree / "build/android-art/rootfs/empty-dir").is_dir())
        self.assertFalse((self.tree / "Scripts/Android/test_skip.py").exists())   # tests are not installed
        self.assertFalse((self.tree / "Tools/Android/helper.cpp").exists())       # build-only sources neither
        self.assertFalse((self.tree / "Scripts/Setup").exists())
        self.assertEqual(json.loads((self.tree / ".asgard-install").read_text())["complete"], True)
        wrapper = self.prefix / "bin/asgard"
        self.assertTrue(os.access(wrapper, os.X_OK))
        self.assertIn("share/bifrost/asgard/Scripts/Android/asgard.py", wrapper.read_text())
        self.assertFalse(list(self.prefix.rglob(".*.new.*")))                     # no temporary files left

    def test_standalone_install_can_pair_the_checkout_desktop_core_without_another_copy(self):
        (self.checkout / "bifrost-emu").write_bytes(b"checkout build")
        name = "libbifrost-desktop.so"
        companion = self.checkout / name
        companion.write_bytes(b"paired desktop core")
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": None})
        self.assertEqual((self.tree / name).read_bytes(), companion.read_bytes())
        self.prefix = self.work / "paired-prefix"
        self.tree = self.prefix / "share/bifrost/asgard"
        installed = self.prefix / "lib/bifrost" / name
        installed.parent.mkdir(parents=True)
        installed.write_bytes(b"installed emulator core")
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": None})
        self.assertFalse((self.tree / name).exists())
        self.assertEqual(installed.read_bytes(), b"installed emulator core")

    def test_explicitly_different_emulator_does_not_copy_checkout_desktop_core(self):
        (self.checkout / "bifrost-emu").write_bytes(b"checkout build")
        name = "libbifrost-desktop.so"
        (self.checkout / name).write_bytes(b"paired desktop core")
        emulator = self.work / "not-the-checkout-build"
        emulator.write_bytes(b"another emulator build")
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": str(emulator)})
        self.assertFalse((self.tree / name).exists())

    def test_the_wrapper_prefers_the_python_the_appimage_installed(self):
        self.run_installer()
        wrapper = self.prefix / "bin/asgard"
        run = lambda: subprocess.run([str(wrapper), "probe"], capture_output=True, text=True,
                                     env=dict(os.environ, PATH=str(self.work / "host-bin") + ":" + os.environ["PATH"]))
        host = self.work / "host-bin/python3"
        host.parent.mkdir()
        host.write_text('#!/bin/sh\necho "host $*"\n'); host.chmod(0o755)
        self.assertTrue(run().stdout.startswith("host "), run().stdout)
        bundled = self.prefix / "share/bifrost/runtime/python/bin/python3"
        bundled.parent.mkdir(parents=True)
        bundled.write_text('#!/bin/sh\necho "bundled $*"\n'); bundled.chmod(0o755)
        output = run().stdout
        self.assertTrue(output.startswith("bundled ") and output.rstrip().endswith("asgard.py probe"), output)

    def test_installed_files_are_readable_by_everyone_and_writable_only_by_the_owner(self):
        private = self.checkout / "build/android-framework/rootfs/bifrost-framework.json"
        private.chmod(0o600)                       # an inventory rewritten through a temporary file
        tool = self.checkout / "Tools/android-tools/aapt2"
        tool.chmod(0o700)
        shared = self.microg / GMS
        shared.chmod(0o666)
        self.run_installer()
        mode = lambda name: stat.S_IMODE((self.tree / name).stat().st_mode)
        self.assertEqual(mode("build/android-framework/rootfs/bifrost-framework.json"), 0o644)
        self.assertEqual(mode("Tools/android-tools/aapt2"), 0o755)
        self.assertEqual(mode(f"build/microg/{GMS}"), 0o644)
        self.assertIn("0 to copy", self.run_installer())
        installed = self.tree / "build/android-framework/rootfs/bifrost-framework.json"
        installed.chmod(0o600)                     # an install made before modes were normalized
        self.assertIn("1 to copy", self.run_installer())
        self.assertEqual(mode("build/android-framework/rootfs/bifrost-framework.json"), 0o644)

    def test_the_install_says_when_the_launcher_cannot_start(self):
        stubs = {name: self.work / "python" / name for name in ("PySide6", "PyQt6")}
        for stub in stubs.values():
            stub.mkdir(parents=True)
            (stub / "__init__.py").write_text("raise ImportError('no Qt')\n")
        os.environ["PYTHONPATH"] = str(self.work / "python")
        self.addCleanup(os.environ.pop, "PYTHONPATH")
        self.assertIn("needs PySide6 or PyQt6", self.run_installer())
        for name in ("PySide6", "PyQt6"):           # either binding is enough
            for stub in stubs.values(): (stub / "__init__.py").write_text("raise ImportError('no Qt')\n")
            (stubs[name] / "__init__.py").write_text("")
            (stubs[name] / "QtWidgets.py").write_text("")
            self.assertNotIn("needs PySide6 or PyQt6", self.run_installer(), name)

    def test_an_unchanged_install_copies_nothing(self):
        self.run_installer()
        self.assertIn("0 to copy", self.run_installer())

    def test_offline_reuses_built_files_without_downloading(self):
        self.forbid_downloads()
        self.run_installer("--offline")
        self.assertEqual((self.tree / "build/microg" / GMS).read_bytes(), RELEASE[GMS])

    def test_offline_rejects_missing_or_corrupt_apks_before_writing(self):
        self.forbid_downloads()
        apk = self.microg / GMS
        apk.unlink()
        self.assertIn("cannot install offline", self.run_installer("--offline", expect=1))
        self.assertFalse(self.prefix.exists())
        apk.write_bytes(b"\0" * len(RELEASE[GMS]))
        self.assertIn("SHA-256 mismatch", self.run_installer("--offline", expect=1))
        self.assertFalse(self.prefix.exists())

    def test_dry_run_writes_nothing(self):
        before = self.snapshot()
        output = self.run_installer("--dry-run")
        self.assertIn("to copy", output)
        self.assertNotIn("would download", output)
        self.assertFalse(self.prefix.exists())
        self.assertEqual(self.snapshot(), before)  # not even __pycache__ from importing android_microg

    def test_dry_run_reports_missing_microg_without_downloading(self):
        self.run_installer()                       # so the plan lists only microG (the listing is cut at 20)
        shutil.rmtree(self.microg)
        self.forbid_downloads()
        before = self.snapshot()
        output = self.run_installer("--dry-run")
        self.assertIn(f"would download microG {GMS}", output)
        self.assertIn(f"would download microG {VENDING}", output)
        self.assertIn(f"update build/microg/{GMS}", output)
        self.assertEqual(self.snapshot(), before)

    def test_dry_run_leaves_a_wrong_size_apk_alone(self):
        (self.microg / GMS).write_bytes(b"short")
        self.forbid_downloads()
        before = self.snapshot()
        output = self.run_installer("--dry-run")
        self.assertIn(f"would download microG {GMS}", output)
        self.assertIn(f"5 bytes, pinned at {len(RELEASE[GMS])}", output)
        self.assertNotIn(f"would download microG {VENDING}", output)
        self.assertEqual(self.snapshot(), before)

    def test_dry_run_does_not_call_an_installed_apk_stale_when_the_checkout_lacks_it(self):
        self.run_installer()
        shutil.rmtree(self.microg)
        output = self.run_installer("--dry-run")
        self.assertIn("2 to copy", output)
        self.assertIn("0 to remove", output)

    def assert_microg_installed(self):
        for name, content in RELEASE.items():
            self.assertEqual((self.microg / name).read_bytes(), content)
            self.assertEqual((self.tree / "build/microg" / name).read_bytes(), content)
        self.assertEqual(json.loads((self.tree / ".asgard-install").read_text())["complete"], True)

    def test_a_real_install_downloads_missing_microg(self):
        (self.microg / GMS).unlink()
        self.run_installer()
        self.assert_microg_installed()

    def test_a_real_install_fills_an_empty_microg_directory(self):
        shutil.rmtree(self.microg)
        self.microg.mkdir()                        # this passed the old directory check
        self.run_installer()
        self.assert_microg_installed()

    def test_a_real_install_creates_the_microg_directory(self):
        shutil.rmtree(self.microg)
        self.run_installer()
        self.assert_microg_installed()

    def test_a_real_install_replaces_empty_and_wrong_size_apks(self):
        (self.microg / GMS).write_bytes(b"")
        (self.microg / VENDING).write_bytes(b"truncated")
        self.run_installer()
        self.assert_microg_installed()

    def test_same_size_wrong_content_is_rejected_by_the_hash_and_installs_nothing(self):
        (self.microg / GMS).write_bytes(b"x" * len(RELEASE[GMS]))
        output = self.run_installer(expect=1)
        self.assertIn("SHA-256 mismatch", output)
        self.assertFalse(self.tree.exists())

    def test_a_failed_download_is_reported_and_installs_nothing(self):
        shutil.rmtree(self.microg)
        shutil.rmtree(self.releases)
        output = self.run_installer(expect=1)
        self.assertIn("cannot provision microG", output)
        self.assertNotIn("Traceback", output)
        self.assertFalse(self.tree.exists())
        self.assertEqual(list(self.microg.iterdir()), [])

    def test_a_truncated_download_keeps_no_partial_file(self):
        (self.microg / GMS).unlink()
        (self.releases / GMS).write_bytes(b"short")
        self.assertIn("cannot provision microG", self.run_installer(expect=1))
        self.assertEqual([path.name for path in self.microg.iterdir()], [VENDING])
        self.assertFalse(self.tree.exists())

    def test_what_a_killed_download_left_behind_is_not_installed(self):
        (self.microg / "tmpabc123").write_bytes(b"partial")
        self.run_installer()
        self.assertFalse((self.tree / "build/microg/tmpabc123").exists())

    def test_uninstall_needs_no_microg(self):
        self.run_installer()
        shutil.rmtree(self.microg)
        self.forbid_downloads()
        self.run_installer("--uninstall")
        self.assertFalse(self.tree.exists())
        self.assertFalse(self.microg.exists())

    def test_the_real_pins_have_the_shape_the_installer_reads(self):
        sys.dont_write_bytecode = True
        sys.path.insert(0, str(REPOSITORY / "Tools/Android"))
        self.addCleanup(sys.path.remove, str(REPOSITORY / "Tools/Android"))
        spec = importlib.util.spec_from_file_location("android_microg", REPOSITORY / "Tools/Android/android_microg.py")
        microg = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(microg)
        self.assertEqual(set(microg.PACKAGES), {"com.google.android.gms", "com.android.vending"})
        for _, name, size, sha256, _ in microg.PACKAGES.values():
            self.assertRegex(name, r"\.apk\Z")
            self.assertGreater(size, 1 << 20)
            self.assertRegex(sha256, r"\A[0-9a-f]{64}\Z")

    def test_empty_or_truncated_runtime_trees_are_rejected(self):
        self.forbid_downloads()                    # and these are found before any download
        for name, build in (("build/android-framework/rootfs/bifrost-framework.json", "android_framework.py"),
                            ("build/android-art/rootfs/bifrost-art.json", "android_art.py")):
            manifest = self.checkout / name
            content = manifest.read_text()
            manifest.unlink()                      # a tree that never finished
            output = self.run_installer(expect=1)
            self.assertIn(f"missing {name}", output)
            self.assertIn(f"python3 Tools/Android/{build} --replace-obsolete", output)    # the tool replaces the tree itself
            self.assertNotIn("rm -rf", output)
            self.assertIn("make provision-asgard", output)
            manifest.write_text("")                # a manifest that is itself empty
            self.assertIn(f"missing {name}", self.run_installer(expect=1))
            manifest.write_text(content)
            self.assertFalse(self.tree.exists())

    def test_an_empty_runtime_directory_is_rejected(self):
        tree = self.checkout / "build/android-framework/rootfs"
        shutil.rmtree(tree)
        tree.mkdir()
        self.assertIn("missing build/android-framework/rootfs/bifrost-framework.json", self.run_installer(expect=1))
        self.assertFalse(self.tree.exists())

    def test_check_prefix_changes_nothing(self):
        before = self.snapshot()
        self.run_installer("--check-prefix")
        self.assertEqual(self.snapshot(), before)

    def test_check_prefix_accepts_our_own_read_only_install(self):
        self.run_installer()
        for directory, _, _ in os.walk(self.tree):
            os.chmod(directory, 0o555)
        self.run_installer("--check-prefix")

    def test_a_foreign_install_location_fails_the_check_and_stops_before_downloading(self):
        self.tree.mkdir(parents=True)
        self.forbid_downloads()
        self.assertIn("not an install made by this script", self.run_installer("--check-prefix", expect=1))
        self.assertIn("not an install made by this script", self.run_installer(expect=1))

    @unittest.skipIf(os.geteuid() == 0, "root can write anywhere")
    def test_a_prefix_owned_by_someone_else_stops_before_downloading(self):
        self.prefix = Path("/proc/bifrost-test-prefix")
        shutil.rmtree(self.microg)
        self.forbid_downloads()
        for arguments in (("--check-prefix",), ()):
            output = self.run_installer(*arguments, expect=1)
            self.assertIn("cannot write to /proc", output)
            self.assertIn("/usr/local needs sudo", output)
        self.assertFalse(self.microg.exists())

    def test_make_provision_asgard_follows_the_setup_order_and_builds_art_once(self):
        make = subprocess.run(["make", "--no-print-directory", "-n", "provision-asgard", "PREFIX=/opt/x", "DESTDIR=/stage"],
                              cwd=REPOSITORY, capture_output=True, text=True)
        self.assertEqual(make.returncode, 0, make.stderr)
        steps = ["install-asgard.py --prefix \"/stage/opt/x\" --check-prefix", "fetch-android-runtime.py", "fetch-aapt2.py",
                 "fetch-android-package-tools.py", "build-android-adapters.py", "android_managed.py build",
                 "android_framework.py", "android_microg.py"]
        place = 0
        for step in steps:
            place = make.stdout.index(step, place)
        self.assertRegex(make.stdout[place:], r"install-asgard\.py --prefix \"/stage/opt/x\"\n")
        art = [line for line in make.stdout.splitlines() if "android_art.py" in line]
        self.assertEqual(art, ["[ -f build/android-art/rootfs/bifrost-art.json ] || "
                               "python3 Tools/Android/android_art.py --replace-obsolete"])

    def make(self, *arguments):
        return subprocess.run(["make", "--no-print-directory", *arguments], cwd=REPOSITORY, capture_output=True, text=True)

    def test_make_install_updates_bifrosts_licenses_beside_those_of_an_appimage(self):
        prefix = self.work / "with spaces"
        licenses = prefix / "share/bifrost/licenses"
        self.assertIn("install-licenses", self.make("-n", "install", "INSTALL_EXISTING=1", f"PREFIX={prefix}").stdout)
        self.assertEqual(self.make("install-licenses", f"PREFIX={prefix}").returncode, 0)
        self.assertFalse(prefix.exists())  # nothing to update: Asgard shows its own LICENSES
        (licenses / "bifrost-emu").mkdir(parents=True)
        for old in ("bifrost-emu-Unlicense.txt", "bifrost-emu/Unlicense.txt", "python-LICENSE.txt"): (licenses / old).write_text("old")
        (licenses / "README.txt").write_text("bifrost-emu 2.2.5\n\nbifrost-emu's own code is in the public domain "
                                             "(bifrost-emu-Unlicense.txt); parts are Apache-2.0\n- Python\n")
        for _ in range(2):
            result = self.make("install-licenses", f"PREFIX={prefix}")
            self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual((licenses / "bifrost-emu-0BSD.txt").read_bytes(), (REPOSITORY / "LICENSE").read_bytes())
        self.assertEqual(sorted(p.name for p in (licenses / "bifrost-emu").iterdir()), sorted(p.name for p in (REPOSITORY / "LICENSES").iterdir()))
        self.assertEqual(sorted(p.name for p in licenses.iterdir()),
                         ["README.txt", "bifrost-emu", "bifrost-emu-0BSD.txt", "python-LICENSE.txt", "zlib-LICENSE.txt"])
        self.assertEqual((licenses / "python-LICENSE.txt").read_text(), "old")  # of the runtime, which stays
        readme = (licenses / "README.txt").read_text()
        self.assertRegex(readme, r"\Abifrost-emu \d+\.\d+\.\d+\S*\n\n.*own code is under the 0BSD license \(bifrost-emu-0BSD\.txt\); parts are Apache-2\.0\n- Python\n")
        self.assertEqual(readme.count("zlib-LICENSE.txt"), 1)

    def test_sudo_make_install_never_compiles_in_a_checkout_someone_else_owns(self):
        """Root compiling after an update would leave root-owned objects in build/ that the next plain make cannot replace."""
        root_of_user = ("INSTALL_UID=0", "CHECKOUT_UID=1000")
        target = self.work / "built" / "bifrost-emu"
        missing = self.make("install-check", f"TARGET={target}", *root_of_user)
        self.assertNotEqual(missing.returncode, 0)
        self.assertIn("is not built. Run make as your user first", missing.stderr)
        target.parent.mkdir()
        target.write_text("")
        target.chmod(0o755)                                                         # newer than every source
        self.assertEqual(self.make("install-check", f"TARGET={target}", *root_of_user).returncode, 0)
        os.utime(target, (946684800, 946684800))                                    # older than the sources
        stale = self.make("install-check", f"TARGET={target}", *root_of_user)
        self.assertNotEqual(stale.returncode, 0)
        self.assertIn("is older than", stale.stderr)
        self.assertIn("sudo make install", stale.stderr)

        def compiles(*arguments):
            plan = self.make("-n", "install", f"TARGET={self.work / 'never-built' / 'bifrost-emu'}", "PREFIX=/opt/x", *arguments)
            self.assertEqual(plan.returncode, 0, plan.stderr)
            return " -c Source/" in plan.stdout
        self.assertTrue(compiles("INSTALL_UID=1000", "CHECKOUT_UID=1000"))           # an ordinary user's install builds first
        self.assertFalse(compiles(*root_of_user))                                    # root only installs what exists
        self.assertTrue(compiles("INSTALL_UID=0", "CHECKOUT_UID=0"))                 # a checkout root owns: nothing to protect
        self.assertTrue(compiles(*root_of_user, "ALLOW_ROOT_BUILD=1"))               # asked for explicitly

    def test_update_copies_only_what_changed_and_removes_what_went_away(self):
        self.run_installer()
        untouched = self.tree / "build/microg" / GMS
        before = untouched.stat()
        (self.checkout / "Scripts/Android/asgard.py").write_text("v2 longer content")          # edited
        (self.checkout / "Scripts/Android/new_module.py").write_text("new")                      # added
        (self.checkout / "Tools/Android/android_old.py").unlink()                                # deleted
        shutil.rmtree(self.checkout / "build/android-art/rootfs/empty-dir")
        output = self.run_installer()
        self.assertIn("2 to copy", output)
        self.assertIn("2 to remove", output)
        self.assertEqual((self.tree / "Scripts/Android/asgard.py").read_text(), "v2 longer content")
        self.assertEqual((self.tree / "Scripts/Android/new_module.py").read_text(), "new")
        self.assertFalse((self.tree / "Tools/Android/android_old.py").exists())
        self.assertFalse((self.tree / "build/android-art/rootfs/empty-dir").exists())
        after = untouched.stat()
        self.assertEqual((before.st_ino, before.st_mtime_ns), (after.st_ino, after.st_mtime_ns))

    def test_a_modified_install_is_repaired_even_when_read_only(self):
        self.run_installer()
        (self.tree / "Scripts/Android/asgard.py").write_text("tampered")
        (self.tree / "Scripts/Android/stray.py").write_text("x")
        for directory, _, _ in os.walk(self.tree):  # a system install's directories
            os.chmod(directory, 0o555)
        self.run_installer()
        self.assertEqual((self.tree / "Scripts/Android/asgard.py").read_text(), "v1 Scripts/Android/asgard.py")
        self.assertFalse((self.tree / "Scripts/Android/stray.py").exists())

    def test_size_alone_and_modification_time_alone_each_trigger_an_update(self):
        self.run_installer()
        size_only = self.tree / "Tools/android-tools/aapt2"
        stamp = size_only.stat()
        os.chmod(size_only, stat.S_IMODE(stamp.st_mode) | 0o200)
        size_only.write_text("shorter")
        os.utime(size_only, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))     # same time, different size
        os.chmod(size_only, stat.S_IMODE(stamp.st_mode))
        self.assertIn("1 to copy", self.run_installer())
        self.assertEqual(size_only.read_text(), "v1 Tools/android-tools/aapt2")
        newer = self.checkout / "Tools/android-tools/apksigner.jar"        # same size, newer time
        stamp = newer.stat()
        os.utime(newer, ns=(stamp.st_atime_ns, stamp.st_mtime_ns + 5_000_000_000))
        self.assertIn("1 to copy", self.run_installer())
        self.assertEqual((self.tree / "Tools/android-tools/apksigner.jar").stat().st_mtime_ns, newer.stat().st_mtime_ns)

    def test_optional_time_component_repairs_same_size_damage_and_drops_stale_copies(self):
        folder = Path("build/android-bionic-time")
        source = self.checkout / folder
        source.mkdir()
        payload = {"libc.so": b"fast", "NOTICE": b"license"}
        pins = {}
        for name, data in payload.items():
            (source / name).write_bytes(data)
            pins[name] = (len(data), hashlib.sha256(data).hexdigest())
        tool = Path("Tools/Android/android_bionic_time.py")
        (self.checkout / tool).write_text((REPOSITORY / tool).read_text() + f"\nFILES = {pins!r}\n")
        self.run_installer()
        target = self.tree / folder / "libc.so"
        stamp = target.stat()
        target.write_bytes(b"oops")
        os.utime(target, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        self.run_installer()
        self.assertEqual(target.read_bytes(), b"fast")
        (source / "NOTICE").write_bytes(b"invalid")
        self.assertIn("fallback", self.run_installer())
        self.assertFalse(target.exists())
        self.assertFalse((target.parent / "NOTICE").exists())
        (source / "NOTICE").write_bytes(payload["NOTICE"])
        self.run_installer()
        self.assertTrue(target.exists())
        source.rename(source.with_name("without-component"))
        self.run_installer()
        self.assertFalse(target.exists())
        # A stock-only AppImage places an empty directory over any previous staging copy.
        source.mkdir()
        self.assertNotIn("fallback", self.run_installer())
        self.assertFalse(target.exists())
        (source / "NOTICE").write_bytes(payload["NOTICE"])
        self.assertIn("fallback", self.run_installer())  # incomplete is not the same as absent

    def test_verify_finds_same_size_edits_that_size_and_time_cannot(self):
        self.run_installer()
        target = self.tree / "Tools/android-tools/aapt2"
        before = target.stat()
        mode = stat.S_IMODE(before.st_mode)
        os.chmod(target, mode | 0o200)
        target.write_text("v9 " + "Tools/android-tools/aapt2")                                  # same length
        os.utime(target, ns=(before.st_atime_ns, before.st_mtime_ns))
        os.chmod(target, mode)
        self.assertIn("0 to copy", self.run_installer())
        self.assertIn("1 to copy", self.run_installer("--verify"))
        self.assertEqual(target.read_text(), "v1 Tools/android-tools/aapt2")

    def test_a_new_image_file_with_the_old_size_and_time_is_copied_before_its_manifest(self):
        # Every file of an Android image has the same fixed time, so a same-size file of a new image passes the
        # size-and-time check; the digest its manifest records does not.
        name = "apex/com.android.art/bin/dalvikvm64"
        image_file = self.framework / name
        image_file.parent.mkdir(parents=True, exist_ok=True)
        image_file.write_text("old image bytes")
        os.utime(image_file, ns=(0, 0))
        self.write_framework_manifest({**self.pins["files"], name: {"sha256": "a" * 64, "executable": False}})
        self.run_installer()
        image_file.write_text("new image bytes")                                                  # same length
        os.utime(image_file, ns=(0, 0))
        self.write_framework_manifest({**self.pins["files"], name: {"sha256": "b" * 64, "executable": False}})
        output = self.run_installer()
        self.assertIn("2 to copy", output)                                                        # the file and the manifest
        self.assertEqual((self.tree / "build/android-framework/rootfs" / name).read_text(), "new image bytes")
        updates = [line.strip() for line in output.splitlines() if line.strip().startswith("update ")]
        self.assertTrue(updates[-1].endswith("bifrost-framework.json"), updates)

    def marker(self):
        return json.loads((self.tree / ".asgard-install").read_text())

    def test_the_install_records_the_emulator_it_belongs_with(self):
        emulator = self.work / "built-emulator"
        emulator.write_bytes(b"emulator build A")
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": str(emulator)})
        self.assertEqual(self.marker()["emulator"], {"sha256": hashlib.sha256(b"emulator build A").hexdigest(),
                                                     "path": str(emulator)})

    def test_without_the_variable_the_checkouts_own_emulator_is_the_one(self):
        (self.checkout / "bifrost-emu").write_bytes(b"checkout build")
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": None})
        self.assertEqual(self.marker()["emulator"]["sha256"], hashlib.sha256(b"checkout build").hexdigest())

    def test_an_install_made_without_an_emulator_records_none_and_is_not_judged(self):
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": str(self.work / "never-built")})
        self.assertIsNone(self.marker()["emulator"])

    def test_the_recorded_emulator_is_what_a_later_run_is_compared_with(self):
        sys.path.insert(0, str(REPOSITORY / "Scripts/Android"))
        import android_pairing
        built, other = self.work / "built", self.work / "other"
        built.write_bytes(b"emulator build A")
        other.write_bytes(b"emulator build B")
        self.run_installer(env={"BIFROST_BUILT_EMULATOR": str(built)})
        self.assertIsNone(android_pairing.mismatch(built, self.tree))                    # updated together
        self.assertIn("different bifrost-emu build", android_pairing.mismatch(other, self.tree))   # emulator updated alone

    def test_an_emulator_older_than_the_sources_is_noted_at_install_time(self):
        (self.checkout / "Makefile").write_text("")
        source = self.checkout / "Source/Part.cpp"
        source.parent.mkdir(parents=True)
        source.write_text("")
        emulator = self.work / "built-emulator"
        emulator.write_bytes(b"x")
        os.utime(emulator, (946684800, 946684800))                                       # built before the source changed
        output = self.run_installer(env={"BIFROST_BUILT_EMULATOR": str(emulator)})
        self.assertIn("is older than Source/Part.cpp", output)
        self.assertIn("Run make first", output)
        os.utime(source, (946684800, 946684800))
        os.utime(emulator, None)                                                         # now newer than every source
        self.assertNotIn("is older than", self.run_installer(env={"BIFROST_BUILT_EMULATOR": str(emulator)}))

    @unittest.skipUnless(shutil.which("git"), "Git is needed for a checkout")
    def test_checkout_advisory_uses_linked_binary_contents_before_dry_run(self):
        source = self.checkout / "Source/Part.cpp"
        source.parent.mkdir()
        source.write_text("int original = 1;\n")
        (self.checkout / "Makefile").write_text("")
        docs = self.checkout / "README.md"
        docs.write_text("Read me.\n")
        built = self.checkout / "bifrost-emu"
        built.write_bytes(b"existing compiled payload")
        work = self.checkout
        def git(*args):
            subprocess.run(["git", "-c", "user.name=Fixture", "-c", "user.email=fixture@example.test",
                            "-c", "commit.gpgsign=false", *args], cwd=work, capture_output=True, check=True)
        def stamp():
            # Emulate the first complete link with an object newer than its source.
            obj = work / "Part.o"
            obj.write_bytes(b"compiled part")
            subprocess.run([sys.executable, "-B", "Scripts/Setup/checkout_build.py", "stamp",
                            "bifrost-emu", "no-previous-link", "Part.o"], cwd=work, check=True)
        git("init")
        git("add", "Source/Part.cpp", "Makefile", "README.md")
        git("commit", "-m", "original")
        stamp()
        docs.write_text("Docs update.\n")
        git("commit", "-am", "docs only")
        (self.checkout / "personal.txt").write_text("not a build input")
        self.assertNotIn("different recorded source files", self.run_installer("--dry-run"))
        source.write_text("int original = 2;\n")
        os.utime(source, ns=(built.stat().st_mtime_ns, built.stat().st_mtime_ns))
        git("commit", "-am", "same version source update")
        before = self.snapshot()
        output = self.run_installer("--dry-run")
        self.assertIn("has different recorded source files", output)
        self.assertIn("Run make first", output)
        self.assertEqual(self.snapshot(), before)
        source.write_text("int original = 3;\n")
        stamp()  # a dirty build: committing the same bytes does not make it stale
        git("commit", "-am", "same source as dirty build")
        self.assertNotIn("different recorded source files", self.run_installer("--dry-run"))
        built.write_bytes(b"replaced binary")
        os.utime(built, None)
        output = self.run_installer("--dry-run")
        self.assertIn("could not be verified", output)
        self.assertNotIn("different recorded source files", output)

    def test_the_makefile_exports_its_build_target_as_the_built_emulator(self):
        include = self.work / "show.mk"
        include.write_text("show:\n\t@echo \"[$$BIFROST_BUILT_EMULATOR]\"\n")
        plain = self.make("-f", "Makefile", "-f", str(include), "show")
        self.assertRegex(plain.stdout, r"\[build/[^\]]+/bifrost-emu\]")
        named = self.make("-f", "Makefile", "-f", str(include), "show", "TARGET=elsewhere/bifrost-emu")
        self.assertIn("[elsewhere/bifrost-emu]", named.stdout)

    def provisioning_stub(self, status=0, makefile=True, stale=()):
        """A checkout (it has a Makefile) whose android_provisioning.py records how it was run and exits with `status`.
        Asked with --check --json, it reports the `stale` titles as out of date."""
        ran = self.work / "provisioning-ran"
        if makefile:
            (self.checkout / "Makefile").write_text("")
        (self.checkout / "Scripts/Android/android_provisioning.py").write_text(
            f"import json, sys\nopen({str(ran)!r}, 'a').write(' '.join(sys.argv[1:]) + '|')\n"
            f"if '--json' in sys.argv:\n"
            f"    print(json.dumps({{'missing': [{{'title': t, 'command': 'rebuild', 'state': 'out of date'}}"
            f" for t in {list(stale)!r}]}}))\n    sys.exit(0)\n"
            f"sys.exit({status})\n")
        return ran

    def test_a_checkout_is_built_before_it_is_installed(self):
        ran = self.provisioning_stub()
        output = self.run_installer()
        self.assertEqual(ran.read_text(), "|")                                 # no arguments: build what is missing or stale
        self.assertIn("Asgard installed in", output)
        self.assertTrue((self.tree / "build/android-managed-launcher/classes.dex").is_file())

    def test_a_failed_build_installs_nothing_and_says_how_to_go_on(self):
        self.provisioning_stub(status=3)
        output = self.run_installer(expect=1)
        self.assertIn("could not build what this checkout needs", output)
        self.assertIn("--no-build", output)
        self.assertFalse(self.prefix.exists())                                  # stopped before anything was written

    def test_dry_run_only_asks_what_would_be_built(self):
        ran = self.provisioning_stub()
        self.run_installer("--dry-run")
        self.assertEqual(ran.read_text(), "--check|")
        self.assertFalse(self.tree.exists())

    def test_dry_run_survives_a_check_that_finds_work_to_do(self):
        self.provisioning_stub(status=1)                                        # --check exits 1 when something is missing
        self.run_installer("--dry-run")

    def test_no_build_installs_what_is_built_and_runs_no_build(self):
        ran = self.provisioning_stub(status=3)
        self.run_installer("--no-build")
        self.assertEqual(ran.read_text(), "--check --json|")                    # asked what is stale, built nothing
        self.assertTrue(self.tree.is_dir())

    def test_an_install_that_does_not_build_refuses_an_out_of_date_part(self):
        self.provisioning_stub(stale=["App launcher"])
        for option in ("--no-build", "--offline"):
            with self.subTest(option=option):
                output = self.run_installer(option, expect=1)
                self.assertIn("App launcher is out of date  ->  rebuild", output)
                self.assertFalse(self.prefix.exists())                          # stopped before anything was written

    def test_a_setup_tree_without_a_makefile_has_nothing_to_build_from(self):
        ran = self.provisioning_stub(status=3, makefile=False)
        self.run_installer()
        self.assertFalse(ran.exists())

    def test_as_root_the_build_runs_as_the_checkouts_owner_with_their_environment(self):
        spec = importlib.util.spec_from_file_location("install_asgard_owner", INSTALLER)
        installer = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(installer)
        installer.ROOT = self.checkout
        with mock.patch.object(installer.os, "geteuid", return_value=0), \
                mock.patch.dict(installer.os.environ, {"SUDO_USER": "x", "XDG_CACHE_HOME": "/root/.cache", "KEEP": "1"}):
            options = installer.owner_options()
        owner = installer.pwd.getpwuid(self.checkout.stat().st_uid)
        self.assertEqual((options["user"], options["group"]), (self.checkout.stat().st_uid, self.checkout.stat().st_gid))
        self.assertEqual((options["env"]["HOME"], options["env"]["USER"], options["env"]["KEEP"]),
                         (owner.pw_dir, owner.pw_name, "1"))
        self.assertFalse([name for name in options["env"] if name.startswith(("SUDO_", "XDG_"))])
        with mock.patch.object(installer.os, "geteuid", return_value=1000):
            self.assertEqual(installer.owner_options(), {})                     # not root: run as ourselves
        installer.ROOT = mock.Mock(**{"stat.return_value": mock.Mock(st_uid=0, st_gid=0)})
        with mock.patch.object(installer.os, "geteuid", return_value=0):
            self.assertEqual(installer.owner_options(), {})                     # a root-owned checkout: root builds

    def test_an_unprovisioned_checkout_names_the_missing_pieces(self):
        shutil.rmtree(self.checkout / "build/android-adapters")
        output = self.run_installer(expect=1)
        self.assertIn("build/android-adapters", output)
        self.assertIn("make android-runtime-adapters", output)
        self.assertIn("make provision-asgard", output)
        self.assertFalse(self.tree.exists())

    def test_a_framework_older_than_its_scripts_is_refused_before_anything_is_copied(self):
        self.forbid_downloads()
        extractor = self.framework / "system/bin/mediaextractor"
        extractor.unlink()                         # provisioned before the scripts pinned this file
        output = self.run_installer(expect=1)
        self.assertIn("missing build/android-framework/rootfs/system/bin/mediaextractor", output)
        self.assertIn("python3 Tools/Android/android_framework.py --replace-obsolete  (in place)", output)
        extractor.write_text("placeholder")
        files = dict(self.pins["files"])
        del files["system/lib64/libsoundpool.so"]  # on disk but not yet in the inventory
        self.write_framework_manifest(files)
        self.assertIn("missing build/android-framework/rootfs/system/lib64/libsoundpool.so", self.run_installer(expect=1))
        self.write_framework_manifest(self.pins["files"], fingerprint="0" * 64)
        output = self.run_installer(expect=1)
        self.assertIn("build/android-framework/rootfs is out of date (Codec adapters changed", output)
        self.assertIn("python3 Tools/Android/android_framework.py --replace-obsolete", output)
        self.assertNotIn("rm -rf", output)
        self.assertFalse(self.tree.exists())

    def test_obsolete_reason_names_each_way_a_framework_tree_becomes_unusable_and_only_those(self):
        reason = "from pathlib import Path\nprint(f.obsolete_reason(Path('build/android-framework/rootfs')))"
        self.assertEqual(self.framework_tool(reason).stdout.strip(), "None")          # current
        self.write_framework_manifest(self.pins["files"], fingerprint="0" * 64)
        self.assertEqual(self.framework_tool(reason).stdout.strip(), "Codec adapters changed")
        manifest = self.framework / "bifrost-framework.json"
        data = json.loads(manifest.read_text())
        manifest.write_text(json.dumps({**data, "codecs": {"adapter_fingerprint": self.pins["codecs"]}, "image_sha256": "1" * 64}))
        self.assertIn("another Android image", self.framework_tool(reason).stdout)
        manifest.write_text(json.dumps({**data, "codecs": {"adapter_fingerprint": self.pins["codecs"]},
                                        "schema_version": self.pins["schema"] + 1}))
        self.assertIn("Unknown framework manifest", self.framework_tool(reason).stdout)
        manifest.write_text("not json")                                                 # unreadable: not judged
        self.assertEqual(self.framework_tool(reason).stdout.strip(), "None")
        manifest.unlink()
        self.assertEqual(self.framework_tool(reason).stdout.strip(), "None")            # absent: nothing to replace

    def test_replace_obsolete_deletes_an_obsolete_tree_read_only_directories_included_and_nothing_else(self):
        # A fresh build would download the image: stop where the ART layer is verified, which comes right after the delete.
        stop = ("from pathlib import Path\nimport sys\n"
                "def stop(*args, **kwargs):\n    print('REACHED-ART-INSTALL')\n    sys.exit(0)\n"
                "f.android_art.install = stop\n"
                "tree = Path('build/android-framework/rootfs')\n"
                "try:\n    f.install(tree, Path('build/android-art/rootfs'), replace_obsolete=True)\n"
                "except ValueError as error:\n    print('REFUSED', error)\n"
                "print('TREE-EXISTS', tree.exists())\n")
        self.write_framework_manifest(self.pins["files"], fingerprint="0" * 64)
        (self.framework / "system").chmod(0o555)                                         # as the image leaves directories
        self.addCleanup(lambda: (self.framework / "system").exists() and (self.framework / "system").chmod(0o755))
        result = self.framework_tool(stop)
        self.assertIn("Replacing the framework runtime", result.stdout)
        self.assertIn("REACHED-ART-INSTALL", result.stdout)
        self.assertFalse(self.framework.exists())

    def test_replace_obsolete_leaves_a_current_tree_a_link_and_an_installed_copy_alone(self):
        script = ("from pathlib import Path\nimport sys\n"
                  "tree = Path('build/android-framework/rootfs')\n"
                  "try:\n    f.install(tree, Path('build/android-art/rootfs'), replace_obsolete=True)\n"
                  "except ValueError as error:\n    print('REFUSED', error)\n"
                  "print('TREE-EXISTS', tree.exists())\n")
        # current: nothing is deleted, whatever else install() decides about it
        self.assertIn("TREE-EXISTS True", self.framework_tool(script).stdout)
        # an installed copy is only ever installed again, even when its manifest is obsolete
        self.write_framework_manifest(self.pins["files"], fingerprint="0" * 64)
        (self.checkout / ".asgard-install").write_text("{}")
        result = self.framework_tool(script).stdout
        self.assertIn("TREE-EXISTS True", result)
        self.assertIn("REFUSED Codec adapters changed", result)
        (self.checkout / ".asgard-install").unlink()
        # a link is refused outright
        moved = self.work / "elsewhere"
        shutil.move(self.framework, moved)
        os.symlink(moved, self.framework)
        self.assertIn("REFUSED Refusing redirected framework runtime", self.framework_tool(script).stdout)
        self.assertTrue(moved.is_dir())
        # discard() itself refuses links and plain files
        for target in (self.framework, self.checkout / "Makefile"):
            (self.checkout / "Makefile").write_text("")
            code = ("from pathlib import Path\ntry:\n    f.android_art.discard(Path(%r))\n    print('DELETED')\n"
                    "except ValueError as error:\n    print('REFUSED', error)\n" % str(target))
            self.assertIn("REFUSED Refusing to delete", self.framework_tool(code).stdout)

    def test_the_art_tree_follows_the_same_rules(self):
        tree = self.checkout / "build/android-art/rootfs"
        script = ("from pathlib import Path\nart = f.android_art\ntree = Path('build/android-art/rootfs')\n"
                  "print(art.obsolete_reason(tree))\n")
        manifest = tree / "bifrost-art.json"
        manifest.write_text(json.dumps({"schema_version": 2, "image_sha256": self.framework_tool(
            "print(f.android_art.IMAGE_SHA256)").stdout.strip()}))
        self.assertEqual(self.framework_tool(script).stdout.strip(), "None")
        manifest.write_text(json.dumps({"schema_version": 1}))
        self.assertIn("older format", self.framework_tool(script).stdout)
        manifest.write_text(json.dumps({"schema_version": 2, "image_sha256": "1" * 64}))
        self.assertIn("another Android image", self.framework_tool(script).stdout)
        scratch = self.work / "art-scratch"                                               # not the fixture's own tree
        (scratch / "apex/deep").mkdir(parents=True)
        (scratch / "apex/deep/file").write_text("x")
        (scratch / "apex/deep").chmod(0o555)
        (scratch / "apex").chmod(0o555)                                                   # read-only, as the image leaves it
        code = f"from pathlib import Path\nf.android_art.discard(Path({str(scratch)!r}))\nprint(Path({str(scratch)!r}).exists())"
        self.assertEqual(self.framework_tool(code).stdout.strip(), "False")

    def test_an_installed_framework_is_never_upgraded_in_place(self):
        self.run_installer()
        (self.tree / "build/android-framework/rootfs/system/bin/mediaextractor").unlink()
        for directory, _, _ in os.walk(self.tree):  # a system install's directories
            os.chmod(directory, 0o555)
        before = self.snapshot()
        error = self.framework_tool("f.install(f.Path('build/android-framework/rootfs'), f.Path('build/android-art/rootfs'))",
                                    root=self.tree, expect=1).stderr
        self.assertIn("ValueError: This Asgard install's Android framework is older than its scripts "
                      "(it lacks system/bin/mediaextractor)", error)
        self.assertIn("sudo make install-asgard", error)
        self.assertEqual(self.snapshot(), before)  # never reaches the image download below ROOT/build

    def test_android_packages_get_an_icon_and_open_with_this_install(self):
        self.run_installer()
        share = self.prefix / "share"
        entry = (share / "applications/bifrost-android-package.desktop").read_text()
        self.assertIn(f'{self.prefix / "bin/asgard"} launcher %F', entry)
        self.assertIn("<svg", (share / "icons/hicolor/scalable/mimetypes/bifrost-android-package.svg").read_text())
        if shutil.which("update-mime-database"):
            self.assertIn("application/vnd.android.package-archive:bifrost-android-package", (share / "mime/icons").read_text())
            self.assertIn("application/x-android-package-bundle:*.xapk", (share / "mime/globs").read_text())

    def test_uninstall_removes_the_install_and_refuses_foreign_directories(self):
        self.run_installer()
        entry = self.prefix / "data/applications/bifrost-app-links.desktop"      # what android_links.register writes
        entry.parent.mkdir(parents=True)
        environment = {"XDG_DATA_HOME": str(self.prefix / "data")}
        entry.write_text("[Desktop Entry]\nExec=python3 /elsewhere/Scripts/Android/asgard.py open-link %u\n")
        self.run_installer("--uninstall", env=environment)
        self.assertTrue(entry.exists())                                          # another install's
        self.run_installer()
        entry.write_text(f"[Desktop Entry]\nExec=python3 {self.tree}/Scripts/Android/asgard.py open-link %u\n")
        self.run_installer("--uninstall", env=environment)
        self.assertFalse(entry.exists())
        self.assertEqual([p for p in (self.prefix / "share").rglob("*android-package*") if p.is_file()], [])
        self.assertFalse(self.tree.exists())
        self.assertFalse((self.prefix / "bin/asgard").exists())
        foreign = self.prefix / "share/bifrost/asgard"
        foreign.mkdir(parents=True)
        (foreign / "keep").write_text("mine")
        self.run_installer("--uninstall", expect=1)
        self.run_installer(expect=1)
        self.assertEqual((foreign / "keep").read_text(), "mine")

    def test_a_symlinked_install_location_is_never_followed(self):
        self.prefix.joinpath("share/bifrost").mkdir(parents=True)
        os.symlink(self.checkout, self.tree)
        self.run_installer(expect=1)
        self.run_installer("--uninstall", expect=1)
        self.assertTrue((self.checkout / "Scripts/Android/asgard.py").exists())


class SourceInstallerPathTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix="bifrost-install-path.")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        self.checkout = self.work / "source"
        (self.checkout / "Scripts/Setup").mkdir(parents=True)
        (self.checkout / "Makefile").touch()
        shutil.copyfile(REPOSITORY / "install.sh", self.checkout / "install.sh")
        self.tools = self.work / "tools"
        self.tools.mkdir()
        for tool in ("dirname", "id", "uname", "grep"):
            (self.tools / tool).symlink_to(shutil.which(tool))
        self.prefix = self.work / r"new install's \folder"

    @staticmethod
    def executable(path):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("#!/bin/sh\nexit 97\n")
        path.chmod(0o755)

    def install_plan(self, *path, mode="--emulator"):
        result = subprocess.run([shutil.which("sh"), self.checkout / "install.sh", mode, "--reuse-build",
                                 "--dry-run", "--prefix", self.prefix],
                                cwd=self.work, capture_output=True, text=True,
                                env={**os.environ, "container": "test", "PATH": os.pathsep.join(map(str, (*path, self.tools)))})
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        return result.stdout

    def test_uses_full_paths_and_reports_both_shadowed_commands(self):
        shadow = self.work / "old install's bin"
        for name in ("bifrost-emu", "asgard"):
            self.executable(shadow / name)
        output = self.install_plan(shadow.name, self.prefix / "bin", mode="--asgard")
        for name, argument in (("bifrost-emu", "game.apk"), ("asgard", "launcher")):
            warning = next(line for line in output.splitlines() if line.startswith(f"{name} on PATH"))
            self.assertEqual(shlex.split(warning)[6], f"{shadow / name}.")
            first_step = next(line for line in output.splitlines() if line.startswith("  '") and f" {argument}  #" in line)
            self.assertEqual(shlex.split(first_step, comments=True), [str(self.prefix / "bin" / name), argument])
        self.assertFalse(self.prefix.exists())

    def test_does_not_mistake_an_alias_to_the_install_for_an_older_copy(self):
        emulator = self.prefix / "bin/bifrost-emu"
        self.executable(emulator)
        alias = self.work / "alias"
        alias.symlink_to(emulator.parent, target_is_directory=True)
        output = self.install_plan(alias, emulator.parent)
        self.assertNotIn("bifrost-emu on PATH", output)
        self.assertIn("./program-arm64  #", output)

    def test_the_menu_installs_from_a_checkout_that_lost_its_executable_bits(self):
        # A copy or an editor can drop the mode, and git says nothing where core.fileMode is off.
        calls = self.work / "calls"
        for name in ("install-deps", "install-rootfs"):
            (self.checkout / f"Scripts/Setup/{name}.sh").write_text(
                f"#!/usr/bin/env bash\nprintf '%s\\n' \"{name} $*\" >> '{calls}'\n")
        for name, body in (("make", f"printf '%s\\n' \"make $*\" >> '{calls}'"), ("nproc", "echo 2"),
                           ("pkg-config", "exit 0")):
            (self.tools / name).write_text(f"#!/bin/sh\n{body}\n")
            (self.tools / name).chmod(0o755)
        (self.tools / "bash").symlink_to(shutil.which("bash"))
        build = ["make -j2", f"make install PREFIX={self.prefix}"]
        emulator = ["install-deps --no-asgard --yes", *build]
        android = ["install-deps --yes", *build, f"make provision-asgard PREFIX={self.prefix}"]
        rootfs = [f"install-rootfs --prefix {self.prefix}"]
        # Enter takes the plain emulator; both menu choices offer its rootfs; --asgard asks nothing.
        for options, answers, steps in (((), "\n\n", emulator + rootfs), ((), "2\n\n", android + rootfs),
                                        (("--asgard",), "", android)):
            with self.subTest(options=options, answers=answers):
                calls.write_text("")
                result = subprocess.run(
                    [shutil.which("sh"), self.checkout / "install.sh", *options, "--prefix", self.prefix],
                    cwd=self.work, input=answers, capture_output=True, text=True,
                    env={**os.environ, "container": "test", "PATH": str(self.tools)})
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertEqual(calls.read_text().splitlines(), steps)

    def test_choice_3_offers_to_build_android_files_that_are_out_of_date(self):
        calls = self.work / "calls"
        (self.tools / "make").write_text(f"#!/bin/sh\nprintf '%s\\n' \"$*\" >> '{calls}'\n")
        (self.tools / "make").chmod(0o755)
        (self.tools / "env").symlink_to(shutil.which("env"))
        check, copy = "install-check INSTALL_EXISTING=1", f"install PREFIX={self.prefix} INSTALL_EXISTING=1"
        asgard = f"install-asgard PREFIX={self.prefix} ASGARD_OFFLINE="
        # The stand-in for the setup check exits 1 when something is out of date.
        for stale, answers, status, steps in ((0, "3\n", 0, [check, asgard + "1", copy]),
                                              (1, "3\n\n", 0, [check, asgard + "0", copy]),
                                              (1, "3\nn\n", 1, [check])):
            with self.subTest(stale=stale, answers=answers):
                (self.tools / "python3").write_text(f"#!/bin/sh\necho 'App launcher (out of date)'\nexit {stale}\n")
                (self.tools / "python3").chmod(0o755)
                calls.write_text("")
                result = subprocess.run(
                    [shutil.which("sh"), self.checkout / "install.sh", "--prefix", self.prefix],
                    cwd=self.work, input=answers, capture_output=True, text=True,
                    env={**os.environ, "container": "test", "PATH": str(self.tools)})
                self.assertEqual(result.returncode, status, result.stdout + result.stderr)
                self.assertEqual(calls.read_text().splitlines(), steps)
                self.assertEqual("Build them now?" in result.stdout, bool(stale))

    def test_reports_missing_command_and_prints_absolute_rootfs_setup(self):
        output = self.install_plan()
        self.assertIn("bifrost-emu is not on PATH", output)
        step = next(line for line in output.splitlines() if line.startswith("  '") and " --setup-rootfs  #" in line)
        self.assertEqual(shlex.split(step, comments=True), [str(self.prefix / "bin/bifrost-emu"), "--setup-rootfs"])
        self.assertFalse(self.prefix.exists())


if __name__ == "__main__":
    unittest.main()
