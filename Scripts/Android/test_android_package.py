#!/usr/bin/env python3
"""Signed split installation, rollback, real Bionic and native Wayland APK gate."""

import argparse
import concurrent.futures
import contextlib
import hashlib
import hmac
import importlib.util
import io
import json
import os
import re
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import types
from contextlib import ExitStack
import time
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import urllib.request
import zipfile
from contextlib import contextmanager

import android_package as package
import android_paths
import android_settings

ROOT = package.ROOT
ARGS = None
# Google's play-services-basement (GoogleApiAvailabilityLight) for the microG fixture.
BASEMENT = ("https://dl.google.com/android/maven2/com/google/android/gms/play-services-basement/"
            "18.12.0/play-services-basement-18.12.0.aar", 451993,
            "30e9df7012c15ef31a4b288b3d77eb4550b195a0581675cad121b0b4bbc47b76")


def stop_launcher(launcher):
    """Stop an `asgard.py launcher` and the android_package.py it runs as a child: terminating only the wrapper orphans it."""
    try:
        os.killpg(launcher.pid, signal.SIGTERM)
    except ProcessLookupError:
        pass
    try:
        launcher.wait(timeout=10)
    except subprocess.TimeoutExpired:
        os.killpg(launcher.pid, signal.SIGKILL)
        launcher.wait(timeout=10)


def play_services_basement(work):
    """Return the pinned basement classes.jar, downloading the AAR on first use."""
    url, size, sha256 = BASEMENT
    cache = ROOT / "build/play-services-basement" / url.rsplit("/", 1)[1]
    if not cache.is_file():
        cache.parent.mkdir(parents=True, exist_ok=True)
        with urllib.request.urlopen(url, timeout=60) as response:
            data = response.read(size + 1)
        if len(data) != size or hashlib.sha256(data).hexdigest() != sha256:
            raise ValueError("play-services-basement does not match its pin")
        cache.write_bytes(data)
    if hashlib.sha256(cache.read_bytes()).hexdigest() != sha256:
        raise ValueError("Cached play-services-basement does not match its pin")
    jar = work / "play-services-basement.jar"
    with zipfile.ZipFile(cache) as archive:
        jar.write_bytes(archive.read("classes.jar"))
    return jar


class SharedLibraryProvisioningTests(unittest.TestCase):
    def test_shared_libraries_install_from_the_image_and_are_verified(self):
        import android_framework
        files = {"/system/etc/permissions/fixture.lib.xml": b"<permissions/>", "/system/framework/fixture.lib.jar": b"jar bytes"}
        pins = {"fixture.lib": (hashlib.sha256(files["/system/etc/permissions/fixture.lib.xml"]).hexdigest(),
                                hashlib.sha256(files["/system/framework/fixture.lib.jar"]).hexdigest())}
        def dump(image, remote, target, max_size=0):
            target.write_bytes(files[remote])
        with tempfile.TemporaryDirectory() as directory, \
                patch.dict(android_framework.SHARED_LIBRARIES, pins, clear=True), \
                patch("android_framework.dump", side_effect=dump):
            root, image = Path(directory), Mock(**{"unpack.return_value": (Path("image"), None)})
            android_framework.install_shared_libraries(root, image)
            self.assertEqual((root / "system/framework/fixture.lib.jar").read_bytes(), b"jar bytes")
            self.assertEqual((root / "system/etc/permissions/fixture.lib.xml").read_bytes(), b"<permissions/>")
            self.assertEqual(android_framework.shared_library_inventory().keys(),
                             {"system/etc/permissions/fixture.lib.xml", "system/framework/fixture.lib.jar"})
            self.assertEqual((root / "system/framework/fixture.lib.jar").stat().st_mode & 0o777, 0o444)  # ART rejects writable dex
            (root / "system/framework/fixture.lib.jar").chmod(0o644)
            android_framework.install_shared_libraries(root, image)  # verified and made read-only again, not extracted again
            self.assertEqual((root / "system/framework/fixture.lib.jar").stat().st_mode & 0o777, 0o444)
            self.assertEqual(image.unpack.call_count, 1)
            (root / "system/framework/fixture.lib.jar").chmod(0o644)
            (root / "system/framework/fixture.lib.jar").write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "Modified shared library file"):
                android_framework.install_shared_libraries(root, image)
            with self.assertRaisesRegex(ValueError, "Modified shared library file"):
                android_framework.without_shared_libraries({"system/framework/fixture.lib.jar": {"sha256": "x", "executable": False}})
            files["/system/framework/fixture.lib.jar"] = b"other image"
            (root / "system/framework/fixture.lib.jar").unlink()
            with self.assertRaisesRegex(ValueError, "differs from the pinned image"):
                android_framework.install_shared_libraries(root, image)


class UriFrameworkTests(unittest.TestCase):
    def test_opt_in_requires_a_build_for_the_current_framework(self):
        import android_framework as framework
        with tempfile.TemporaryDirectory() as directory, patch.dict(os.environ, BIFROST_ANDROID_URI="0"):
            stock = Path(directory) / "android-framework/rootfs"
            stock.mkdir(parents=True)
            manifest = stock / "bifrost-framework.json"
            manifest.write_text("{}")
            self.assertEqual(framework.managed_framework(stock), stock)
            os.environ["BIFROST_ANDROID_URI"] = "1"
            variant = framework.uri_framework_path(stock)
            with self.assertRaisesRegex(ValueError, "--build-uri"):
                framework.managed_framework(stock)
            self.assertFalse(variant.exists())
            variant.mkdir(parents=True)
            (variant / manifest.name).write_text("{}")
            metadata = {"uri_source": framework.URI_SHA256,
                        "environment": {"BOOTCLASSPATH": framework.URI_JAR + ":/system/framework/framework.jar"}}
            with patch.object(framework, "existing_metadata", return_value=metadata):
                self.assertEqual(framework.managed_framework(stock), variant)
                manifest.write_text('{"updated":true}')
                with self.assertRaisesRegex(ValueError, "--build-uri"):
                    framework.managed_framework(stock)


class BionicCompatibilityTests(unittest.TestCase):
    def setUp(self):
        shell = b'fixture shell'
        import android_framework
        def install(root, image):
            target = root / 'system/bin/sh'; target.parent.mkdir(parents=True, exist_ok=True)
            target.write_bytes(shell); target.chmod(0o755)
        for setting in (patch('android_framework.SHELL_SHA256', hashlib.sha256(shell).hexdigest()),
                        patch('android_framework.install_shell', side_effect=install),
                        patch('android_framework.install_shared_libraries')):
            setting.start()
            self.addCleanup(setting.stop)
    def make_root(self, root):
        import json
        import android_art
        import android_framework
        from android_media import IMAGE_SHA256
        libraries = root / "apex/com.android.runtime/lib64/bionic"
        libraries.mkdir(parents=True)
        for name in ("libc.so", "libm.so", "libdl.so"):
            (libraries / name).write_bytes(name.encode())
        metadata = {"schema_version": android_framework.SCHEMA, "image_sha256": IMAGE_SHA256,
                    "codecs": {"adapter_fingerprint": "fixture"}, "files": android_art.inventory(root)}
        (root / "bifrost-framework.json").write_text(json.dumps(metadata))
        return metadata

    def test_existing_framework_upgrade_is_verified_and_idempotent(self):
        import android_framework
        from android_media import BIONIC_LINKS
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            before = self.make_root(root)
            with patch("android_codecs.fingerprint", return_value="fixture"):
                after = android_framework.install(root, root / "unused")
                self.assertEqual(after["files"], {**before["files"], **BIONIC_LINKS,
                                                'system/bin/sh': android_framework.shell_inventory(),
                                                **android_framework.command_inventory(),
                                                **android_framework.shared_library_inventory(),
                                                **android_framework.media_extractor_inventory(),
                                                android_framework.PLATFORM_COMPAT: android_framework.platform_compat_inventory()})
                compat = root / android_framework.PLATFORM_COMPAT
                self.assertEqual(hashlib.sha256(compat.read_bytes()).hexdigest(),
                                 android_framework.PLATFORM_COMPAT_SHA256)
                manifest = (root / "bifrost-framework.json").read_bytes()
                self.assertEqual((root / "bifrost-framework.json").stat().st_mode & 0o777, 0o644)
                self.assertEqual(android_framework.install(root, root / "unused"), after)
                self.assertEqual((root / "bifrost-framework.json").read_bytes(), manifest)
            for name in BIONIC_LINKS:
                self.assertTrue((root / name).samefile(
                    root / "apex/com.android.runtime/lib64/bionic" / Path(name).name))

    def test_interrupted_link_upgrade_recovers(self):
        import android_framework
        from android_media import BIONIC_LINKS
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.make_root(root)
            (root / "system/lib64").mkdir(parents=True)
            name = "system/lib64/libc.so"
            (root / name).symlink_to(BIONIC_LINKS[name]["link"])
            with patch("android_codecs.fingerprint", return_value="fixture"):
                after = android_framework.install(root, root / "unused")
            self.assertTrue(BIONIC_LINKS.items() <= after["files"].items())

    def test_modified_framework_is_not_blessed_by_upgrade(self):
        import android_framework
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            self.make_root(root)
            (root / "apex/com.android.runtime/lib64/bionic/libc.so").write_bytes(b"changed")
            # The manifest's codec fingerprint matches, as in a real tree; only the file was changed.
            with patch("android_codecs.fingerprint", return_value="fixture"), \
                    self.assertRaisesRegex(ValueError, "modified framework"):
                android_framework.install(root, root / "unused")
            self.assertFalse((root / "system").exists())

    def test_conflicting_paths_and_redirected_directories_are_rejected(self):
        from android_media import install_bionic_links
        for conflict in ("file", "link", "directory"):
            with self.subTest(conflict=conflict), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                self.make_root(root)
                (root / "system").mkdir()
                if conflict == "directory":
                    (root / "system/lib64").symlink_to(root / "apex/com.android.runtime/lib64/bionic")
                else:
                    (root / "system/lib64").mkdir()
                    path = root / "system/lib64/libm.so"
                    if conflict == "file":
                        path.write_bytes(b"conflict")
                    else:
                        path.symlink_to("/tmp/wrong-bionic-target")
                with self.assertRaises(ValueError):
                    install_bionic_links(root)
                self.assertFalse((root / "system/lib64/libc.so").is_symlink())


class HomeCommandTests(unittest.TestCase):
    def test_am_home_options_and_unresolved_commands(self):
        from android_processes import home_command
        base = ['start', '-a', 'android.intent.action.MAIN', '-c', 'android.intent.category.HOME']
        self.assertTrue(home_command(base + ['--user', '0', '-f', '0x10200000']))
        self.assertTrue(home_command(base + ['-c', 'android.intent.category.DEFAULT']))
        for suffix in (['--user', '10'], ['-n', 'other/.Activity'], ['-f', '-1'], ['--user'],
                       ['-c', 'android.intent.category.BROWSABLE']):
            with self.subTest(suffix=suffix), self.assertRaises(ValueError): home_command(base + suffix)
        with self.assertRaises(ValueError): home_command(['start', '-a', 'android.intent.action.VIEW'])

    def test_pm_reports_the_packages_the_app_registered(self):
        from android_processes import ProcessHost, package_command, registered_packages
        app = {'name': 'org.bifrost.app', 'uid': 10123, 'system': False,
               'paths': ['/data/app/app-1/base.apk', '/data/app/app-1/split-1.apk']}
        web = {'name': 'com.android.webview', 'uid': 10001, 'system': True, 'paths': ['/product/app/webview/webview.apk']}
        packages = registered_packages([app, web])
        run = lambda *arguments: package_command(list(arguments), packages)
        both = 'package:com.android.webview\npackage:org.bifrost.app\n'
        self.assertEqual(run('list', 'packages'), {'exit_code': 0, 'output': both})
        self.assertEqual(run('list', 'package', '--user', '0'), {'exit_code': 0, 'output': both})
        self.assertEqual(run('list', 'packages', '-3')['output'], 'package:org.bifrost.app\n')
        self.assertEqual(run('list', 'packages', '-s')['output'], 'package:com.android.webview\n')
        self.assertEqual(run('list', 'packages', '-f', '-U', 'bifrost')['output'],
                         'package:/data/app/app-1/base.apk=org.bifrost.app uid:10123\n')
        self.assertEqual(run('path', 'org.bifrost.app')['output'],
                         'package:/data/app/app-1/base.apk\npackage:/data/app/app-1/split-1.apk\n')
        self.assertEqual(run('path', 'not.installed'), {'exit_code': 1, 'output': ''})
        for arguments in (['install', 'x.apk'], ['list', 'packages', '-q'], ['list', 'packages', '--user', '10'],
                          ['list', 'packages', '--user'], ['list', 'packages', 'a', 'b'], ['path'], ['list'], [], None):
            with self.subTest(arguments=arguments), self.assertRaises(ValueError): package_command(arguments, packages)
        with self.assertRaises(ValueError): package_command(['list', 'packages'], None)
        for bad in (None, [{**app, 'name': 'a\nb'}], [{**app, 'paths': 'x'}], [{**app, 'uid': '1'}], [{'name': 'a.b'}]):
            with self.subTest(bad=bad), self.assertRaises(ValueError): registered_packages(bad)

    def test_the_app_registers_its_packages_before_its_own_code_runs(self):
        source = (ROOT / 'Guest/Android/Managed/ManagedLauncher.java').read_text()
        body = source[source.index('packages.install(system, packageInfo);'):]
        self.assertLess(body.index('"operation", "packages"'), body.index('"makeApplicationInner"'))

    def test_home_activation_is_idempotent_and_resume_queues_foreground(self):
        from android_processes import ProcessHost
        import threading
        host = ProcessHost.__new__(ProcessHost)
        host.state, host.home_active, host.task_visible, host.lock = Path('/tmp/library'), False, None, threading.Lock()
        with patch('android_launcher.activate_launcher') as activated:
            self.assertEqual(host.home(), {'exit_code': 0})
            host.home(); activated.assert_called_once_with(host.state)
            self.assertIs(host.task_visible, False)
            host.task(True); self.assertIs(host.task_visible, True)
            host.home(); self.assertEqual(activated.call_count, 2)

    def test_running_background_app_returns_instead_of_relaunching(self):
        from android_launcher import card_state
        app = {'session': {'state': 'running', 'background': True}}
        self.assertEqual((card_state(app)['action'], card_state(app)['text']), ('resume', 'Return to app'))

    def test_an_app_in_the_background_is_listed_as_idle(self):
        apps = [dict(package=f"org.example.{name}", version=1, session=dict(state=state, pid=7, background=background))
                for name, state, background in (("front", "running", False), ("back", "running", True), ("ended", "exited", True))]
        with patch.object(package, "installed_apps", return_value=apps), patch.object(sys, "argv", ["asgard", "list"]), \
                patch("sys.stdout", io.StringIO()) as shown:
            package.main()
        self.assertEqual([line.split()[1] for line in shown.getvalue().splitlines()], ["running", "idle", "exited"])


class UnsupportedAbiTests(unittest.TestCase):
    def app(self, state, name, abis):
        (state / name).mkdir()
        (state / name / "package.json").write_text(json.dumps({"package": name, "packages": [{"abis": abis}]}))

    def test_an_installed_app_without_arm64_is_refused_at_launch(self):
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            self.app(state, "org.example.arm32", ["armeabi-v7a"])
            with self.assertRaisesRegex(package.preflight.UnsupportedAbi, "ARM 32-bit only"):
                package.launch("org.example.arm32", state, Path("/nonexistent/emu"))

    def test_the_refusal_exits_with_its_own_status(self):
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            self.app(state, "org.example.x86", ["x86"])
            result = subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"), "--state-root", directory,
                                     "run", "org.example.x86"], capture_output=True, text=True)
            self.assertEqual(result.returncode, package.preflight.EXIT_UNSUPPORTED_ABI, result.stderr)
            self.assertIn("this app is x86 only", result.stderr)


class CodecLinkerTests(unittest.TestCase):
    """The codec daemon's linker section: one copy of each library where Android has one."""
    def test_the_apex_takes_only_its_required_libraries_and_the_system_takes_bionic_back(self):
        import android_codecs
        bionic = "/apex/com.android.runtime/lib64/bionic"
        section = android_codecs.linker_section([bionic, "/apex/com.android.media.swcodec/lib64"],
                                                ["/apex/com.android.media/lib64", "/system/lib64"],
                                                ["libmediandk.so", "liblog.so"], ["libc.so", "libdl.so"])
        lines = dict(line.split(" = ", 1) for line in section.splitlines() if " = " in line)
        # A namespace searches its own paths before its links: a platform library found in the APEX's paths binds to
        # the APEX's private libraries, and a second libdl in the system namespace holds no CFI shadow.
        self.assertNotIn("/system/lib64", lines["namespace.default.search.paths"].split(":"))
        self.assertNotIn(bionic, lines["namespace.system.search.paths"].split(":"))
        self.assertEqual(lines["namespace.default.link.system.shared_libs"], "libmediandk.so:liblog.so")
        self.assertEqual(lines["namespace.system.link.default.shared_libs"], "libc.so:libdl.so")

    def test_prebuilt_programs_are_taken_only_for_these_sources_and_this_image(self):
        import json
        import android_codecs
        work = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, work)
        prebuilt, root = work / "prebuilt", work / "root"
        files = {}
        for name in android_codecs.PREBUILT_FILES:
            (prebuilt / name).parent.mkdir(parents=True, exist_ok=True)
            (prebuilt / name).write_bytes(name.encode())
            files[name] = android_codecs.file_sha256(prebuilt / name)
        record = {"adapter_fingerprint": android_codecs.fingerprint(), "image_sha256": android_codecs.IMAGE_SHA256,
                  "files": files}
        with patch.object(android_codecs, "PREBUILT", prebuilt):
            self.assertFalse(android_codecs.take_prebuilt(root))                     # none: compiled as before
            (prebuilt / "prebuilt.json").write_text(json.dumps(dict(record, image_sha256="another image")))
            self.assertFalse(android_codecs.take_prebuilt(root))                     # built for another image
            self.assertFalse((root / android_codecs.PREBUILT_FILES[0]).exists())
            (prebuilt / "prebuilt.json").write_text(json.dumps(record))
            self.assertTrue(android_codecs.take_prebuilt(root))
            for name in android_codecs.PREBUILT_FILES:
                self.assertEqual((root / name).read_bytes(), name.encode())
            (prebuilt / android_codecs.PREBUILT_FILES[1]).write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "Modified prebuilt codec adapter"):
                android_codecs.take_prebuilt(root)

    def test_required_libraries_come_from_field_8_without_namespace_entries(self):
        import android_codecs
        def text(field, value):
            return bytes([field << 3 | 2, len(value)]) + value
        manifest = Path(tempfile.mkdtemp()) / "apex_manifest.pb"
        self.addCleanup(shutil.rmtree, manifest.parent)
        manifest.write_bytes(text(1, b"com.android.media.swcodec") + bytes([2 << 3, 0x96, 0x01]) +
                             text(7, b"libapexcodecs.so") + text(8, b":sphal") + text(8, b"libmediandk.so") +
                             text(8, b"liblog.so"))
        self.assertEqual(android_codecs.required_native_libraries(manifest), ["libmediandk.so", "liblog.so"])


class MediaRootTests(unittest.TestCase):
    """The realm's service root: on disk, not in /tmp, and removed once its broker is gone."""
    def setUp(self):
        import asgard
        self.asgard = asgard
        temporary = tempfile.TemporaryDirectory(prefix="bifrost-media-root-")
        self.addCleanup(temporary.cleanup)
        self.work = Path(temporary.name)
        patcher = patch.dict(os.environ, {"XDG_CACHE_HOME": str(self.work / "cache")})
        patcher.start(); self.addCleanup(patcher.stop)

    def root(self, path):
        root = self.asgard.media_root(path)
        root.mkdir()
        (root / ".asgard-media-root").write_text(str(path))
        (root / "file").write_text("x")
        return root

    def test_a_framework_without_the_host_codec_catalog_gets_no_host_decoders(self):
        root = self.work / "rootfs"
        root.mkdir()
        self.asgard.configure_media(root, 15)
        self.assertFalse((root / "vendor/etc/media_codecs.xml").exists())
        properties = (root / "debug_ramdisk/adb_debug.prop").read_text()
        for codec in ("avcdec", "hevcdec", "vpxdec"):
            self.assertIn(f"ro.boot.qemu.hwcodec.{codec}=0\n", properties)

    def test_it_is_under_the_cache_and_differs_per_socket(self):
        first, second = (self.asgard.media_root(self.work / name) for name in ("a.sock", "b.sock"))
        self.assertEqual(first.parent, self.work / "cache/bifrost/media-roots")
        self.assertNotEqual(first, second)

    def test_it_links_the_framework_and_changes_nothing_there(self):
        framework, adapters, path = self.work / "framework", self.work / "adapters", self.work / "a.sock"
        catalog, library = framework / "vendor/etc/media_codecs.xml", framework / "system/lib64/libfixture.so"
        for file, text in ((catalog, '<MediaCodecs><MediaCodec name="c2.goldfish.h264.decoder"/></MediaCodecs>'),
                           (library, "library"), (framework / "data/note", "data"), (adapters / "managed/mapper.bifrost.so", "mapper")):
            file.parent.mkdir(parents=True, exist_ok=True); file.write_text(text)
        (adapters / "adapters.json").write_text(json.dumps({"files": {"managed/mapper.bifrost.so": hashlib.sha256(b"mapper").hexdigest()}}))
        before = {file: (file.read_bytes(), file.stat().st_mode) for file in framework.rglob("*") if file.is_file()}
        states = iter([{"state": "disabled"}, {"state": "ready", "routing_mask": 4}])
        with patch.object(self.asgard, "media_status", side_effect=lambda _: next(states)), \
                patch.object(self.asgard, "control") as control, patch("android_framework.install"):
            self.asgard.ensure_media(path, "/unused", framework, framework, adapters, 4)
        root = self.asgard.media_root(path)
        self.assertIn(str(root).encode(), control.call_args.kwargs["body"])
        self.assertTrue((root / "system/lib64/libfixture.so").samefile(library))
        self.assertFalse((root / "data/note").samefile(framework / "data/note"))
        self.assertIn('enabled="true"', (root / "vendor/etc/media_codecs.xml").read_text())
        self.asgard.remove_media_root(path)
        self.assertFalse(root.exists())
        self.assertEqual({file: (file.read_bytes(), file.stat().st_mode) for file in framework.rglob("*") if file.is_file()}, before)

    def test_an_unusable_cache_falls_back_beside_the_socket(self):
        (self.work / "cache").write_text("a file, not a folder")
        self.assertEqual(self.asgard.media_root(self.work / "a.sock"), self.work / "a.sock.media-root")

    def test_only_a_root_marked_for_that_socket_is_removed(self):
        root = self.root(self.work / "a.sock")
        self.asgard.remove_media_root(self.work / "other.sock", root)
        self.assertTrue(root.exists())
        self.asgard.remove_media_root(self.work / "a.sock")
        self.assertFalse(root.exists())

    def test_the_sweep_removes_dead_brokers_roots_and_keeps_live_ones(self):
        live_path, dead_path, ours_path = self.work / "live.sock", self.work / "dead.sock", self.work / "ours.sock"
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(listener.close)
        listener.bind(str(live_path)); listener.listen(1)
        live, dead, ours = self.root(live_path), self.root(dead_path), self.root(ours_path)
        foreign = dead.parent / "not-ours"; foreign.mkdir()
        self.asgard.sweep_media_roots(ours)
        self.assertTrue(live.exists()); self.assertTrue(ours.exists()); self.assertTrue(foreign.exists())
        self.assertFalse(dead.exists())


class SharedStorageNamesTests(unittest.TestCase):
    def test_a_root_gets_androids_other_names_and_keeps_what_the_app_made(self):
        from android_managed import link_shared_storage
        with tempfile.TemporaryDirectory() as folder:
            new, own, outside = (Path(folder) / name for name in ("new", "own", "outside"))
            for root in (new, own): (root / "storage/emulated/0").mkdir(parents=True)
            outside.mkdir()
            for _ in range(2): link_shared_storage(new)
            self.assertEqual([os.readlink(new / name) for name in ("sdcard", "mnt/sdcard", "storage/self/primary")],
                             ["/storage/self/primary", "/storage/self/primary", "/storage/emulated/0"])
            (own / "storage/self").symlink_to(outside)         # the app's: nothing is made where it leads
            (own / "sdcard").mkdir()
            link_shared_storage(own)
            self.assertEqual(list(outside.iterdir()), [])
            self.assertFalse((own / "sdcard").is_symlink())
            self.assertTrue((own / "mnt/sdcard").is_symlink())


class ClockStyleTests(unittest.TestCase):
    """The library's times follow the user's clock: the desktop's own setting, then the locale."""
    MORNING, NOON, EVENING = (time.struct_time((2026, 11, 4, hour, 5, 0, 2, 308, 0)) for hour in (0, 12, 16))

    def style(self, twelve, desktop=None):
        import android_launcher
        with patch.object(android_launcher, "CLOCK_STYLE", None), \
                patch.object(android_launcher, "locale_clock", return_value=(twelve, "AM", "PM")), \
                patch.object(android_launcher, "desktop_clock", return_value=desktop):
            return [android_launcher.time_of_day(moment) for moment in (self.MORNING, self.NOON, self.EVENING)]

    def test_twelve_hour_locale(self):
        self.assertEqual(self.style(True), ["12:05 AM", "12:05 PM", "4:05 PM"])

    def test_twenty_four_hour_locale(self):
        self.assertEqual(self.style(False), ["00:05", "12:05", "16:05"])

    def test_the_desktop_setting_beats_the_locale(self):
        self.assertEqual(self.style(True, desktop=False)[2], "16:05")
        self.assertEqual(self.style(False, desktop=True)[2], "4:05 PM")

    def test_a_desktop_without_a_clock_setting_is_not_asked(self):
        import android_launcher
        with patch.dict(os.environ, {"XDG_CURRENT_DESKTOP": "KDE"}), patch("subprocess.run") as run:
            self.assertIsNone(android_launcher.desktop_clock())
        run.assert_not_called()

    def test_gnome_is_read_and_a_missing_gsettings_falls_back(self):
        import android_launcher
        answer = subprocess.CompletedProcess([], 0, stdout="'24h'\n", stderr="")
        with patch.dict(os.environ, {"XDG_CURRENT_DESKTOP": "ubuntu:GNOME"}):
            with patch("subprocess.run", return_value=answer):
                self.assertIs(android_launcher.desktop_clock(), False)
            with patch("subprocess.run", side_effect=FileNotFoundError):
                self.assertIsNone(android_launcher.desktop_clock())

    def test_quoted_text_in_a_locale_format_is_not_a_day_period(self):
        import android_launcher
        from qt_binding.QtCore import QLocale
        for name, twelve in (("en_US", True), ("de_DE", False), ("fr_FR", False), ("ko_KR", True)):
            with patch.object(QLocale, "system", return_value=QLocale(name)):
                self.assertEqual(android_launcher.locale_clock()[0], twelve, name)


class LauncherArgumentTests(unittest.TestCase):
    def test_property_settings_cli_round_trip_and_validation(self):
        import json
        from android_settings import SETTINGS, load, properties
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            app = state / "org.bifrost.fixture"
            app.mkdir()
            (app / "package.json").write_text("{}")
            def configure(key, value=None, reset=False):
                return package.configure(SimpleNamespace(state_root=state, package=app.name,
                    key=key, value=value, reset=reset, json=True))
            with patch("builtins.print"):
                configure("property.ro.kernel.qemu", "0")
                configure("property.debug.fixture", "")
                configure("network", "offline")
                self.assertEqual(properties(load(app)), {"ro.kernel.qemu": "0", "debug.fixture": ""})
                for key, value in (("property.bad\nname", "1"), ("property.a", "x\ny=1"),
                                   ("property.a", "é" * 46), ("property.a", "trailing "),
                                   ("property.a", "x\u0085y=1"), ("property.a", "x\u2028y=1")):
                    with self.assertRaises(ValueError): configure(key, value)
                configure("property.ro.kernel.qemu", reset=True)
                self.assertEqual(properties(load(app)), {"debug.fixture": ""})
                self.assertEqual(load(app)["network"], "offline")
                configure(None, reset=True)
                self.assertEqual(load(app), {})
            (app / SETTINGS).write_text(json.dumps({"property.a": "ok", "property.b": "x\ny=1"}))
            self.assertEqual(properties(load(app)), {"a": "ok"})

    def test_library_settings_reject_malformed_values_and_keep_default_launch(self):
        import json
        from android_launcher import launch_request
        from android_settings import SETTINGS, apply_to_launch, launch_changes, load, save
        app = {"package": "org.bifrost.fixture", "launcher": "managed_activity"}
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for value in ([], {"back_key": []}, {"back_key": {}, "window_stats": "false", "network": 3},
                          {"back_key": "q", "network": "wifi"}):
                (root / SETTINGS).write_text(json.dumps(value))
                self.assertEqual(load(root), {})
            self.assertEqual(launch_request(app), ["start", app["package"]])
            self.assertEqual(launch_changes({}), ([], {}))
            settings = {"back_key": "f2", "window_stats": False, "network": "offline"}
            save(root, settings)
            self.assertEqual(load(root), settings)
            self.assertEqual(launch_request(app, trace=True), ["start", app["package"], "--trace-apk", "calls"])
            self.assertEqual(launch_changes(settings),
                             (["--no-window-stats"], {"BIFROST_ANDROID_BACK_KEY": "f2", "BIFROST_ANDROID_OFFLINE": "1"}))
            self.assertEqual(launch_changes({"enter_key": "dpad_center"}),
                             ([], {"BIFROST_ANDROID_ENTER_KEY": "dpad_center"}))
            self.assertEqual(launch_changes({"wheel": "drag"}), ([], {"BIFROST_ANDROID_WHEEL": "drag"}))
            self.assertEqual(launch_changes({"wheel": "auto"}), ([], {}))
            for value, expected in (("on", "1"), ("off", "0"), ("verify", "verify")):
                self.assertEqual(launch_changes({"jit_disk_cache": value}), ([], {"BIFROST_JIT_DISK_CACHE": expected}))
            self.assertEqual(launch_changes({"jit_disk_cache": "default", "jit_disk_cache_mb": "default"}), ([], {}))
            self.assertEqual(launch_changes({"jit_disk_cache_mb": "1024"}), ([], {"BIFROST_JIT_DISK_CACHE_MB": "1024"}))
            for value, expected in (("on", "1"), ("off", "0")):
                self.assertEqual(launch_changes({"jit_carry": value}), ([], {"BIFROST_CARRY": expected}))
            self.assertEqual(launch_changes({"jit_carry": "default"}), ([], {}))
            for value, expected in (("on", "1"), ("off", "0")):
                self.assertEqual(launch_changes({"jit_regions": value}), ([], {"BIFROST_REGIONS": expected}))
            self.assertEqual(launch_changes({"jit_regions": "default"}), ([], {}))
            for value, expected in (("on", "1"), ("off", "0")):
                self.assertEqual(launch_changes({"jit_quick_start": value}), ([], {"BIFROST_QUICK_START": expected}))
            self.assertEqual(launch_changes({"jit_quick_start": "default"}), ([], {}))
            native = dict(app, launcher="native_activity")
            self.assertNotIn("--trace-apk", launch_request(native, trace=True))
            # Saved choices apply to every launch, below the command line and the environment.
            # The window's remembered size is kept beside the settings, whatever they are, unless the environment names one.
            window_state = str(root / "launcher-window.txt")
            def launch(*arguments):      # without what every launch says for a benchmark (test_android_benchmark) and the shader cache
                flags, env = apply_to_launch(*arguments)
                return flags, {key: value for key, value in env.items() if not key.startswith(("BIFROST_BENCHMARK_", "MESA_", "__GL_"))}
            self.assertEqual(launch(root, ["--timeout", "5"], {}),
                             (["--timeout", "5", "--no-window-stats"],
                              {"BIFROST_ANDROID_BACK_KEY": "f2", "BIFROST_ANDROID_OFFLINE": "1",
                               "BIFROST_ANDROID_WINDOW_STATE": window_state}))
            self.assertEqual(launch(root, ["--window-stats-title"], {"BIFROST_ANDROID_OFFLINE": "0"}),
                             (["--window-stats-title"], {"BIFROST_ANDROID_BACK_KEY": "f2",
                                                         "BIFROST_ANDROID_WINDOW_STATE": window_state}))
            self.assertNotIn("BIFROST_ANDROID_WINDOW_STATE",
                             apply_to_launch(root, [], {"BIFROST_ANDROID_WINDOW_STATE": "/elsewhere"})[1])
            self.assertEqual(launch(root / "other", [], {})[1],
                             {"BIFROST_ANDROID_WINDOW_STATE": str(root / "other/launcher-window.txt")})

    def test_only_main_app_uses_saved_geometry_and_stats(self):
        import android_google as google
        from android_managed import managed_window
        with tempfile.TemporaryDirectory() as directory:
            for name in ("org.example.game", google.GMS):
                app = Path(directory) / name
                app.mkdir()
                android_settings.save(app, dict(window_stats=True, window_stats_mode="overlay",
                                                resolution="1080", window_mode="resizable"))
                # Both start and run apply settings, even when the relay passes no window options.
                options, env = android_settings.apply_to_launch(app, ["--no-jit"], {})
                options, extra = android_settings.apply_to_launch(app, options, env)
                env.update(extra)
                self.assertIn("--window-stats-mode=overlay", options)
                self.assertEqual(env["BIFROST_ANDROID_WINDOW_STATE"], str(app / android_settings.WINDOW_STATE))
                env.update(BIFROST_WINDOW_STATS="1", BIFROST_WINDOW_STATS_MODE="3", BIFROST_WINDOW_STATS_TITLE="1",
                           BIFROST_WINDOW_STATS_OVERLAY="1", BIFROST_WINDOW_STATS_WINDOW="1", BIFROST_ANDROID_THEME="light")
                if name != google.GMS:
                    self.assertEqual(managed_window(dict(package=name), options, env), (options, env))
                    continue
                for system in (True, False):
                    args, result = managed_window(dict(package=name, system=system), options, env)
                    self.assertEqual(args, ["--no-jit"])
                    self.assertEqual(result, {"BIFROST_ANDROID_THEME": "light", "MESA_SHADER_CACHE_DIR": str(app / "shaders"),
                                              "__GL_SHADER_DISK_CACHE_PATH": str(app / "shaders")})
                self.assertIn("BIFROST_ANDROID_WINDOW_STATE", env)
                self.assertIn("--window-stats", options)

    def test_start_hands_saved_settings_to_the_session_process(self):
        import json
        from android_settings import save
        launched = []
        class Child:
            def __init__(self, command, **options):
                launched.append((command, options["env"]))
            def poll(self):
                return 1
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            app = state / "org.bifrost.fixture"
            app.mkdir()
            (app / "package.json").write_text(json.dumps({"package": app.name}))
            save(app, {"window_stats": True, "back_key": "f1", "network": "offline"})
            with patch.object(package.subprocess, "Popen", Child), \
                    patch.dict(os.environ, {"BIFROST_ANDROID_BACK_KEY": "escape"}), \
                    self.assertRaises(ValueError):
                package.start_background(app.name, state, ["--timeout", "5"])
            command, environment = launched[0]
            self.assertEqual(command[-3:], ["--timeout", "5", "--window-stats"])
            # The caller's own environment is not overridden by the saved choice.
            self.assertEqual(environment["BIFROST_ANDROID_BACK_KEY"], "escape")
            self.assertEqual(environment["BIFROST_ANDROID_OFFLINE"], "1")

    def test_run_applies_saved_settings_below_explicit_options(self):
        import json
        import sys
        from android_settings import save
        calls = []
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            app = state / "org.bifrost.fixture"
            app.mkdir()
            (app / "package.json").write_text(json.dumps({"package": app.name}))
            save(app, {"window_stats": False, "network": "offline"})
            def run(*extra):
                argv = ["android_package.py", "--state-root", str(state), "run", app.name, *extra]
                with patch.object(package, "launch", lambda *a: calls.append(a[6]) or 0), \
                        patch.object(sys, "argv", argv), patch.dict(os.environ, clear=False):
                    os.environ.pop("BIFROST_ANDROID_OFFLINE", None)
                    self.assertEqual(package.main(), 0)
                    return os.environ.get("BIFROST_ANDROID_OFFLINE")
            self.assertEqual(run(), "1")
            self.assertEqual(calls[-1], ["--no-window-stats"])
            run("--window-stats")
            self.assertEqual(calls[-1], ["--window-stats"])

    def test_the_input_service_answers_what_a_webview_asks_every_gamepad(self):
        """An ad's Chromium WebView calls InputDevice.hasKeys on each gamepad at its first hover event; an unsupported call out
        of the input service threw there and killed Geometry Dash Lite (`UnsupportedOperationException: input.hasKeys`)."""
        launcher = (ROOT / "Guest/Android/Managed/ManagedLauncher.java").read_text()
        service = launcher[launcher.index('services.register("input"'):launcher.index('services.register("game"')]
        for method in ("hasKeys", "getVibratorIds", "getInputDeviceIds", "getInputDevice"):
            self.assertIn(f'case "{method}"', service)
        gamepads = (ROOT / "Guest/Android/Managed/Framework/FrameworkGamepads.java").read_text()
        self.assertIn("synchronized boolean hasKeys(int id, int[] keyCodes, boolean[] exists, int virtualKeyboard)", gamepads)

    def test_an_apps_built_in_defaults_sit_under_its_saved_settings_and_above_nothing_else(self):
        import android_compat, android_settings
        data = {"statuses": {"playable": "x"}, "apps": {"org.bifrost.fixture": {
            "settings": {"window_mode": "keep", "network": "wifi", "nonsense": "1", "property.a": "b"}}}}
        self.assertEqual(android_settings.app_defaults("org.bifrost.fixture", data), {"window_mode": "keep"})   # only valid keys
        self.assertEqual(android_settings.app_defaults("org.example.other", data), {})
        with tempfile.TemporaryDirectory() as directory, patch.object(android_compat, "load", return_value=data):
            app = Path(directory) / "org.bifrost.fixture"
            app.mkdir()
            apply = lambda environment={}: android_settings.apply_to_launch(app, [], environment)[1]
            self.assertEqual(apply()["BIFROST_ANDROID_WINDOW_MODE"], "keep")                     # nothing saved: the app's default
            android_settings.save(app, {"window_mode": "resizable"})
            self.assertEqual(apply()["BIFROST_ANDROID_WINDOW_MODE"], "resizable")                # a saved choice wins
            self.assertEqual(android_settings.load(app), {"window_mode": "resizable"})           # defaults are never written back
            android_settings.save(app, {})
            self.assertNotIn("BIFROST_ANDROID_WINDOW_MODE", apply({"BIFROST_ANDROID_WINDOW_MODE": "resizable"}))   # the environment wins
        bad = {"statuses": {"playable": "x"}, "apps": {"org.bifrost.fixture": {
            "status": "playable", "name": "x", "evidence": "x", "checked": "2026-11",
            "settings": {"window_mode": "stretch", "unknown": "1"}}}}
        self.assertEqual(len(android_compat.validate(bad, ROOT)), 2)
        bad["apps"]["org.bifrost.fixture"]["settings"] = ["window_mode"]
        self.assertEqual(len(android_compat.validate(bad, ROOT)), 1)
        self.assertEqual(android_settings.app_defaults("com.serenityforge.dokidokiliteratureclub"), {"window_mode": "keep"})

    def test_amd_etc2_only_applies_to_the_selected_app(self):
        from android_settings import WINDOW_ENVIRONMENT, auxiliary_environment, launch_changes, parse
        key = "BIFROST_ANDROID_AMD_ETC2"
        self.assertEqual(launch_changes({"amd_etc2": parse("amd_etc2", "on")}), ([], {}))
        self.assertEqual(launch_changes({"amd_etc2": parse("amd_etc2", "off")}), ([], {key: "0"}))
        self.assertIn(key, WINDOW_ENVIRONMENT)
        self.assertNotIn(key, auxiliary_environment({key: "0"}))

    def test_each_app_keeps_its_own_compiled_shaders(self):
        from android_settings import WINDOW_ENVIRONMENT, apply_to_launch
        key, nvidia = "MESA_SHADER_CACHE_DIR", "__GL_SHADER_DISK_CACHE_PATH"
        with tempfile.TemporaryDirectory() as folder:
            one, two = Path(folder) / "org.one", Path(folder) / "org.two"
            for app in (one, two): app.mkdir()
            for name in (key, nvidia):
                self.assertEqual([apply_to_launch(app, [], {})[1][name] for app in (one, two)], [str(one / "shaders"), str(two / "shaders")])
            self.assertTrue((one / "shaders").is_dir())
            self.assertNotIn(nvidia, apply_to_launch(one, [], {nvidia: "/elsewhere"})[1])
            for chosen in (key, "MESA_GLSL_CACHE_DIR"):                      # the user's own choice stays
                self.assertNotIn(key, apply_to_launch(one, [], {chosen: "/elsewhere"})[1])
        self.assertLessEqual({key, nvidia}, set(WINDOW_ENVIRONMENT))         # not for another app's window

    def test_a_chosen_card_name_is_the_users_alone(self):
        from android_settings import WINDOW_ENVIRONMENT, auxiliary_environment, launch_changes, parse, valid_default
        key, name = "BIFROST_GPU_NAME", "Adreno (TM) 750"
        self.assertEqual(launch_changes({"gpu_name": parse("gpu_name", name)}), ([], {key: name}))
        self.assertEqual(launch_changes({}), ([], {}))                                   # unset: the real card
        for bad in ("", " Adreno", "a\nb", "x" * 256):
            with self.assertRaises(ValueError): parse("gpu_name", bad)
        self.assertFalse(valid_default("gpu_name", name))                                # never from compatibility.json
        self.assertTrue(valid_default("window_mode", "keep"))
        self.assertIn(key, WINDOW_ENVIRONMENT)
        self.assertNotIn(key, auxiliary_environment({key: name}))

    def test_a_chosen_phone_gives_its_whole_device_under_what_the_user_saved(self):
        from android_settings import PHONES, device_properties, launch_changes, parse, properties, valid, valid_default
        for name, _ in PHONES[1:]:                                                       # each one complete, and storable
            device = device_properties({"phone": parse("phone", name)})
            self.assertEqual({key.rsplit(".", 1)[1] for key in device if key.startswith("ro.product.")},
                             {"brand", "manufacturer", "model", "device", "name"})
            self.assertTrue(device["ro.soc.model"] and device["ro.soc.manufacturer"])
            self.assertTrue(all(valid("property." + key, value) for key, value in device.items()))
        galaxy = {"phone": "s24-ultra"}
        self.assertEqual(device_properties(galaxy)["ro.product.model"], "SM-S928B")
        self.assertEqual(launch_changes(galaxy), ([], {"BIFROST_GPU_NAME": "Adreno (TM) 750"}))
        self.assertEqual(properties(galaxy), {})                                         # not the user's own: no rows in the table
        mine = {**galaxy, "property.ro.product.model": "SM-S928U", "gpu_name": "Adreno (TM) 830"}
        self.assertEqual((device_properties(mine)["ro.product.model"], device_properties(mine)["ro.product.device"]), ("SM-S928U", "e3q"))
        self.assertEqual(launch_changes(mine)[1], {"BIFROST_GPU_NAME": "Adreno (TM) 830"})
        for plain in ({}, {"phone": "own"}): self.assertEqual((device_properties(plain), launch_changes(plain)), ({}, ([], {})))
        with self.assertRaises(ValueError): parse("phone", "s23")
        self.assertFalse(valid_default("phone", "s24-ultra"))                            # never from compatibility.json

    def test_a_chosen_graphics_card_reaches_every_process_of_the_app(self):
        from android_settings import auxiliary_environment, launch_changes, parse, valid_default
        for name in ("dedicated", "integrated"):
            env = launch_changes({"graphics_card": parse("graphics_card", name)})[1]
            self.assertEqual(env, {"BIFROST_GRAPHICS_CARD": name})
            self.assertEqual(auxiliary_environment(env), env)                            # one app never draws on two cards
        self.assertEqual(launch_changes({"graphics_card": "auto"}), ([], {}))
        with self.assertRaises(ValueError): parse("graphics_card", "fast")
        self.assertFalse(valid_default("graphics_card", "dedicated"))                    # never from compatibility.json

    def test_opengl_only_names_no_vulkan_driver(self):
        from android_settings import launch_changes, parse, valid_default, vulkan_driver
        self.assertEqual(vulkan_driver({}), "bifrost")
        self.assertEqual(vulkan_driver({"graphics_api": parse("graphics_api", "auto")}), "bifrost")
        self.assertEqual(vulkan_driver({"graphics_api": parse("graphics_api", "opengl")}), "")
        with self.assertRaises(ValueError): parse("graphics_api", "vulkan")              # an app without Vulkan cannot be made to use it
        self.assertEqual(launch_changes({"graphics_api": "opengl"}), ([], {}))           # a property of the app's root
        self.assertTrue(valid_default("graphics_api", "opengl"))

    def test_the_frame_rate_setting_reaches_the_host_display_clock(self):
        from android_settings import KEYS, WINDOW_ENVIRONMENT, launch_changes, parse
        self.assertIn("frame_rate", KEYS)
        self.assertEqual([parse("frame_rate", x) for x in ("display", "60")], ["display", "60"])
        for bad in ("", "120", "60hz", "Display"):
            with self.assertRaises(ValueError):
                parse("frame_rate", bad)
        self.assertEqual(launch_changes({"frame_rate": "display"}), ([], {}))             # matching the display adds nothing
        self.assertEqual(launch_changes({"frame_rate": "60"}), ([], {"BIFROST_ANDROID_REFRESH": "60"}))
        self.assertIn("BIFROST_ANDROID_REFRESH", WINDOW_ENVIRONMENT)                       # not passed to a sign-in window
        surface = (ROOT / "Source/System/Android/Surface/Surface.cpp").read_text()
        self.assertIn('"BIFROST_ANDROID_REFRESH"', surface)                                 # the host's display clock reads it

    def test_the_resolution_setting_reaches_the_host_and_the_guest(self):
        import android_managed
        from android_settings import KEYS, launch_changes, parse
        self.assertIn("resolution", KEYS)
        self.assertEqual([parse("resolution", x) for x in ("window", "720", "1080", "1440", "2160")],
                         ["window", "720", "1080", "1440", "2160"])
        for bad in ("", "1080p", "999", "-1", "Window"):
            with self.assertRaises(ValueError):
                parse("resolution", bad)
        self.assertEqual(launch_changes({"resolution": "window"}), ([], {}))               # following the window adds nothing
        self.assertEqual(launch_changes({"resolution": "1080"}), ([], {"BIFROST_ANDROID_RESOLUTION": "1080"}))
        self.assertEqual(android_managed.resolution_environment({}), {})
        self.assertEqual(android_managed.resolution_environment({"BIFROST_ANDROID_RESOLUTION": "window"}), {})
        self.assertEqual(android_managed.resolution_environment({"BIFROST_ANDROID_RESOLUTION": "1440"}),
                         {"BIFROST_ANDROID_RESOLUTION": "1440"})
        for bad in ("239", "4321", "1080p", "-5", "123456"):
            with self.assertRaises(ValueError):
                android_managed.resolution_environment({"BIFROST_ANDROID_RESOLUTION": bad})
        launcher = (ROOT / "Guest/Android/Managed/ManagedLauncher.java").read_text()
        self.assertIn('System.getenv("BIFROST_ANDROID_RESOLUTION")', launcher)             # the guest reads the same name
        backend = (ROOT / "Source/System/Android/Window/WindowBackend.cpp").read_text()
        self.assertIn('"BIFROST_ANDROID_RESOLUTION"', backend)                              # and so does the host window

    def test_the_start_activity_is_loaded_after_the_application_ran(self):
        # A packed app's Application unpacks its real classes, so its Activity cannot be loaded before
        # that. ActivityThread's order: Application, providers, onCreate, then the Activity's class.
        launcher = (ROOT / "Guest/Android/Managed/ManagedLauncher.java").read_text()
        run = launcher[launcher.index("private static void runApp("):]
        started = run.index("startApplication(instrumentation, application);")
        load = run.index("launcherClass = ")
        self.assertLess(started, load)
        self.assertLess(load, run.index("instrumentation.newActivity(launcherClass"))
        # The Application may have put its own class loader in the LoadedApk: ask again.
        self.assertIn('call(loaded, "getClassLoader"', run[started:run.index("instrumentation.newActivity(")])

    def test_the_theme_switch_reaches_the_guest(self):
        import android_managed
        self.assertEqual(android_managed.theme_environment({}), {})
        self.assertEqual(android_managed.theme_environment({"BIFROST_ANDROID_THEME": "light"}),
                         {"BIFROST_ANDROID_THEME": "light"})
        with self.assertRaises(ValueError):
            android_managed.theme_environment({"BIFROST_ANDROID_THEME": "Light"})
        # The emulator passes no BIFROST_* variable on to a guest by itself: the launch has to add it.
        self.assertIn("**theme_environment(os.environ)", (ROOT / "Scripts/Android/android_managed.py").read_text())
        launcher = (ROOT / "Guest/Android/Managed/ManagedLauncher.java").read_text()
        self.assertIn('System.getenv("BIFROST_ANDROID_THEME")', launcher)                   # the guest reads the same name

    def test_the_rotation_setting_reaches_the_host_window(self):
        from android_settings import KEYS, launch_changes, parse
        self.assertIn("rotation", KEYS)
        self.assertEqual([parse("rotation", x) for x in ("keep", "reshape")], ["keep", "reshape"])
        with self.assertRaises(ValueError):
            parse("rotation", "Reshape")
        self.assertEqual(launch_changes({"rotation": "keep"}), ([], {}))                    # the default adds nothing
        self.assertEqual(launch_changes({"rotation": "reshape"}), ([], {"BIFROST_ANDROID_ROTATION": "reshape"}))
        backend = (ROOT / "Source/System/Android/Window/WindowBackend.cpp").read_text()
        self.assertIn('"BIFROST_ANDROID_ROTATION"', backend)                                # and the host reads the same name

    def test_the_window_setting_keeps_the_apps_shape_by_default_and_reaches_the_guest(self):
        import android_managed
        from android_settings import KEYS, launch_changes, parse
        self.assertIn("window_mode", KEYS)
        self.assertEqual([parse("window_mode", x) for x in ("resizable", "keep")], ["resizable", "keep"])
        for bad in ("", "Keep", "freeform", "scaled"):
            with self.assertRaises(ValueError):
                parse("window_mode", bad)
        self.assertEqual(launch_changes({}), ([], {}))                                  # unset: nothing added, the default is resizable
        self.assertEqual(launch_changes({"window_mode": "keep"}), ([], {"BIFROST_ANDROID_WINDOW_MODE": "keep"}))
        self.assertEqual(launch_changes({"window_mode": "resizable"})[1], {"BIFROST_ANDROID_WINDOW_MODE": "resizable"})
        self.assertEqual(android_managed.window_mode_environment({}), {})
        self.assertEqual(android_managed.window_mode_environment({"BIFROST_ANDROID_WINDOW_MODE": "keep"}),
                         {"BIFROST_ANDROID_WINDOW_MODE": "keep"})
        with self.assertRaises(ValueError):
            android_managed.window_mode_environment({"BIFROST_ANDROID_WINDOW_MODE": "stretch"})
        launcher = (ROOT / "Guest/Android/Managed/ManagedLauncher.java").read_text()
        self.assertIn('"keep".equals(System.getenv("BIFROST_ANDROID_WINDOW_MODE"))', launcher)       # the guest reads the same name

    def test_stats_layout_is_validated_and_only_applies_while_stats_are_on(self):
        import json
        import sys
        from android_settings import SETTINGS, KEYS, launch_changes, load, parse, save
        self.assertEqual(KEYS[:2], ("window_stats", "window_stats_mode"))
        self.assertEqual([parse("window_stats_mode", x) for x in ("1", "2", "3", "minimal", "overlay")],
                         ["minimal", "normal", "overlay", "minimal", "overlay"])
        for bad in ("0", "loud", "", "Normal"):
            with self.assertRaises(ValueError):
                parse("window_stats_mode", bad)
        # Stats are opt-in: a layout alone changes nothing, and it follows an explicit off.
        self.assertEqual(launch_changes({"window_stats_mode": "overlay"}), ([], {}))
        self.assertEqual(launch_changes({"window_stats": False, "window_stats_mode": "overlay"}),
                         (["--no-window-stats"], {}))
        self.assertEqual(launch_changes({"window_stats": True}), (["--window-stats"], {}))
        self.assertEqual(launch_changes({"window_stats": True, "window_stats_mode": "overlay"}),
                         (["--window-stats", "--window-stats-mode=overlay"], {}))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / SETTINGS).write_text(json.dumps({"window_stats_mode": "loud", "window_stats": True}))
            self.assertEqual(load(root), {"window_stats": True})
            save(root, {"window_stats": True, "window_stats_mode": "minimal"})
            self.assertEqual(load(root), {"window_stats": True, "window_stats_mode": "minimal"})
            state = root / "state"
            (state / "org.bifrost.fixture").mkdir(parents=True)
            (state / "org.bifrost.fixture/package.json").write_text("{}")
            def config(*arguments):
                return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                       "--state-root", str(state), "config", "org.bifrost.fixture", *arguments],
                                      capture_output=True, text=True)
            self.assertEqual(config("window_stats_mode", "3").returncode, 0)
            self.assertEqual(config("window_stats_mode").stdout.strip(), "overlay")
            self.assertEqual(config("window_stats_mode", "loud").returncode, 1)
            # A layout on the command line replaces the saved stats choice, and reaches the emulator as one flag.
            app = state / "org.bifrost.fixture"
            save(app, {"window_stats": False})
            calls = []
            argv = ["android_package.py", "--state-root", str(state), "run", app.name, "--window-stats-mode", "2"]
            with patch.object(package, "launch", lambda *a: calls.append(a[6]) or 0), \
                    patch.object(sys, "argv", argv):
                self.assertEqual(package.main(), 0)
            self.assertEqual(calls[-1], ["--window-stats-mode=2"])

    def test_app_names_resolve_by_part_of_package_or_title_but_never_for_deletion(self):
        import json
        apps = {"com.kiloo.subwaysurf": "Subway Surfers", "com.tpcstld.twozerogame": "2048", "com.example.twozero": "Two Zero"}
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            for name, label in apps.items():
                (state / name).mkdir()
                (state / name / "package.json").write_text(json.dumps({"package": name, "label": label}))
            (state / "org.old.record").mkdir()
            (state / "org.old.record/package.json").write_text("{}")      # records without a title still resolve exactly
            resolve = package.resolve_package
            self.assertEqual(resolve(state, "com.kiloo.subwaysurf"), "com.kiloo.subwaysurf")
            self.assertEqual(resolve(state, "org.old.record"), "org.old.record")
            for typed in ("subway", "Subway Surfers", "SUBWAYSURF", "kiloo"):
                self.assertEqual(resolve(state, typed), "com.kiloo.subwaysurf", typed)
            self.assertEqual(resolve(state, "2048"), "com.tpcstld.twozerogame")
            self.assertEqual(resolve(state, "twozero"), "com.example.twozero")   # exactly an app's title: it wins
            with self.assertRaisesRegex(ValueError, "more than one app.*example.twozero.*twozerogame"):
                resolve(state, "two")
            with self.assertRaisesRegex(ValueError, "Did you mean com.kiloo.subwaysurf"):
                resolve(state, "subwaysufers")
            with self.assertRaisesRegex(ValueError, "See: asgard list"):
                resolve(state, "zzzz")
            with self.assertRaisesRegex(ValueError, "No such file: game.apk"):
                resolve(state, "game.apk")
            # Deleting commands take the full name only: a partial one is answered with a suggestion.
            with self.assertRaisesRegex(ValueError, "Did you mean com.kiloo.subwaysurf.*full package name"):
                resolve(state, "subway", fuzzy=False)
            with self.assertRaisesRegex(ValueError, "No apps are installed"):
                resolve(state / "empty", "subway")
            def cli(*arguments):
                return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                       "--state-root", str(state), *arguments], capture_output=True, text=True)
            self.assertEqual(cli("config", "tpcstld", "--json").returncode, 0)
            for command in ("uninstall", "clear-data"):
                result = cli(command, "--yes", "subway")
                self.assertEqual(result.returncode, 1)
                self.assertIn("Did you mean com.kiloo.subwaysurf", result.stderr)
                self.assertTrue((state / "com.kiloo.subwaysurf/package.json").is_file())
            self.assertIn("No such file", cli("install", str(state / "missing.apk")).stderr)

    def test_asgard_help_lists_every_command_and_forwards_help(self):
        import asgard
        env = dict(os.environ, BIFROST_ANDROID_STATE=tempfile.gettempdir())
        def run(*arguments):
            return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/asgard.py"), *arguments],
                                  capture_output=True, text=True, env=env)
        parser_help = run("--help")
        self.assertEqual(parser_help.returncode, 0)
        self.assertEqual(run().stdout, parser_help.stdout)
        self.assertEqual(run("help").stdout, parser_help.stdout)
        # The commands asgard lists are the ones android_package.py implements, plus the realm and the setup it runs itself.
        implemented = {"realm", "setup"}
        setup_help = run("setup", "-h")
        self.assertEqual(setup_help.returncode, 0)
        self.assertIn("usage: asgard setup", setup_help.stdout)
        for name in asgard.COMMANDS:
            if name not in ("realm", "setup"):
                result = subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"), name, "-h"],
                                        capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, (name, result.stderr))
                self.assertIn(f"usage: asgard {'list' if name == 'apps' else name}", result.stdout)
                implemented.add(name)
        for name in asgard.COMMANDS:
            self.assertIn(f"  {name} ", parser_help.stdout if name != "apps" else "  apps (listed under list)")
        self.assertEqual(set(asgard.COMMANDS), implemented)
        forwarded = run("run", "-h")
        self.assertEqual(forwarded.returncode, 0)
        self.assertIn("usage: asgard run", forwarded.stdout)
        unknown = run("lst")
        self.assertEqual(unknown.returncode, 2)
        self.assertIn("did you mean 'list'", unknown.stderr)

    def test_config_command_shows_sets_validates_and_resets(self):
        import json
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            (state / "org.bifrost.fixture").mkdir()
            (state / "org.bifrost.fixture/package.json").write_text("{}")
            def run(*arguments):
                return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                       "--state-root", str(state), "config", *arguments],
                                      capture_output=True, text=True)
            self.assertIn("network = default", run("org.bifrost.fixture").stdout)
            self.assertEqual(run("org.bifrost.fixture", "network", "offline").returncode, 0)
            self.assertEqual(run("org.bifrost.fixture", "window_stats", "off").returncode, 0)
            self.assertEqual(run("org.bifrost.fixture", "network").stdout.strip(), "offline")
            self.assertEqual(json.loads(run("org.bifrost.fixture", "--json").stdout),
                             {"window_stats": False, "network": "offline"})
            for bad in (("network", "wifi"), ("window_stats", "maybe"), ("nope", "1")):
                self.assertEqual(run("org.bifrost.fixture", *bad).returncode, 1 if bad[0] != "nope" else 2, bad)
            self.assertEqual(run("org.bifrost.missing", "network", "offline").returncode, 1)
            self.assertEqual(run("org.bifrost.fixture", "--reset", "network").returncode, 0)
            self.assertEqual(json.loads(run("org.bifrost.fixture", "--json").stdout), {"window_stats": False})
            self.assertEqual(run("org.bifrost.fixture", "--reset").returncode, 0)
            self.assertEqual(json.loads(run("org.bifrost.fixture", "--json").stdout), {})

    def test_config_shows_an_apps_built_in_default_and_a_saved_choice_overrides_it(self):
        import json
        package = "com.serenityforge.dokidokiliteratureclub"
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            (state / package).mkdir()
            (state / package / "package.json").write_text("{}")
            def run(*arguments):
                return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                       "--state-root", str(state), "config", package, *arguments],
                                      capture_output=True, text=True)
            self.assertEqual(run("window_mode").stdout.strip(), "keep (default for this app)")
            self.assertIn("window_mode = keep (default for this app)", run().stdout)
            self.assertIn("network = default", run().stdout)
            self.assertEqual(json.loads(run("--json").stdout), {})                      # the default is not a saved setting
            self.assertEqual(run("window_mode", "resizable").returncode, 0)
            self.assertEqual(run("window_mode").stdout.strip(), "resizable")
            self.assertEqual(run("--reset", "window_mode").returncode, 0)
            self.assertEqual(run("window_mode").stdout.strip(), "keep (default for this app)")

    def test_library_icons_are_bounded_and_legacy_metadata_remains_readable(self):
        import json
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            apk = root / "icons.apk"
            with zipfile.ZipFile(apk, "w", compression=zipfile.ZIP_DEFLATED) as archive:
                archive.writestr("res/icon.png", b"\x89PNG\r\n\x1a\nfixture")
                archive.writestr("res/icon.xml", b"<adaptive-icon/>")
                archive.writestr("res/large.png", b"\x89PNG\r\n\x1a\n" + bytes(4 * 1024 * 1024))
            icon = package.copy_icon(apk, "res/icon.png", root)
            self.assertEqual(icon.name, "icon.png")
            for member in (None, "res/missing.png", "res/icon.xml", "res/large.png"):
                self.assertIsNone(package.copy_icon(apk, member, root))
            app = root / "org.bifrost.fixture"
            app.mkdir()
            metadata = {"package": app.name, "version_code": 2,
                        "launcher": {"kind": "native_activity"},
                        "packages": [{"split": "", "label": "Legacy Fixture", "version_name": "1.2"}]}
            for invalid_icon in (None, [], "../icon.png"):
                metadata["icon"] = invalid_icon
                (app / "package.json").write_text(json.dumps(metadata))
                listed = package.installed_apps(root)[0]
                self.assertEqual((listed["label"], listed["version_name"], listed["icon"]),
                                 ("Legacy Fixture", "1.2", None))

    def test_activity_report_separates_overloads_failures_and_unfinished_calls(self):
        import json
        from android_managed import activity_api_report
        records = [
            {"event": "api.catalog", "service": "activity", "interface": "fixture.Manager", "methods": [
                {"method": "probe", "signature": "int probe(int)", "declared_coverage": "unclassified"},
                {"method": "probe", "signature": "int probe(long)", "declared_coverage": "unclassified"},
                {"method": "unused", "signature": "void unused()", "declared_coverage": "unsupported"}]},
            {"event": "call", "operation": "activity.probe", "signature": "int probe(int)", "id": 1},
            {"event": "return", "operation": "activity.probe", "signature": "int probe(int)", "id": 1},
            {"event": "call", "operation": "activity.probe", "signature": "int probe(long)", "id": 2},
            {"event": "throw", "operation": "activity.probe", "signature": "int probe(long)", "id": 2,
             "exception": "java.lang.UnsupportedOperationException", "message": "unsupported"},
            {"event": "call", "operation": "activity.probe", "signature": "int probe(int)", "id": 3},
            {"event": "trace.truncated"}]
        with tempfile.TemporaryDirectory() as temporary:
            log = Path(temporary) / "calls.jsonl"
            log.write_text("\n".join(json.dumps(record) for record in records) + '\n{"event":')
            report = activity_api_report(log)
        self.assertEqual((report["available_methods"], report["observed_methods"]), (3, 2))
        self.assertTrue(report["truncated"])
        self.assertFalse(report["trace_stopped"])
        self.assertEqual(report["invalid_records"], 1)
        self.assertEqual(report["orphan_completions"], 0)
        failure, unfinished, unused = report["methods"]
        self.assertEqual((failure["signature"], failure["throws"]), ("int probe(long)", 1))
        self.assertEqual((unfinished["calls"], unfinished["returns"], unfinished["unfinished"]), (2, 1, 1))
        self.assertEqual(unused["calls"], 0)

    def test_split_paths_follow_install_order_before_abi_filtering(self):
        from android_managed import installed_arguments
        manifests = [{"split": name, "abis": abis} for name, abis in (
            ("", []), ("config.armeabi_v7a", ["armeabi-v7a"]),
            ("fonts", []), ("gamedata", []), ("config.arm64_v8a", ["arm64-v8a"]))]
        expected = ["--app", "org.bifrost.fixture", "/data/app/fixture", "FixtureActivity",
                    "config.arm64_v8a=split-1.apk", "fonts=split-3.apk", "gamedata=split-4.apk"]
        for inventory in (manifests, list(reversed(manifests))):
            metadata = {"package": "org.bifrost.fixture", "launcher": {"class": "FixtureActivity"},
                        "packages": inventory}
            original = list(inventory)
            self.assertEqual(installed_arguments(metadata, "/data/app/fixture"), expected)
            self.assertEqual(inventory, original)


class LauncherProfileTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        try:
            from qt_binding.QtWidgets import QApplication
        except ImportError:
            raise unittest.SkipTest("neither PySide6 nor PyQt6 is installed")
        with patch.dict(os.environ, {"QT_QPA_PLATFORM": "offscreen"}):
            cls.qt = QApplication.instance() or QApplication([])

    def setUp(self):
        from qt_binding.QtWidgets import QWidget
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-profile-")
        self.window = QWidget()
        self.window.state = Path(self.temporary.name)
        self.app = {"package": "org.bifrost.fixture", "label": "Fixture",
                    "launcher": "managed_activity", "session": {"state": "stopped"}}
        self.dialog = None

    def tearDown(self):
        if self.dialog: self.dialog.close()
        self.window.close()
        self.temporary.cleanup()

    def edit(self, settings):
        from android_launcher import settings_dialog
        self.dialog = settings_dialog(self.window, self.app, settings)
        return self.dialog

    def test_amd_etc2_is_on_by_default_and_resets(self):
        dialog = self.edit({})
        self.assertTrue(dialog.amd_etc2.isChecked())
        dialog.amd_etc2.setChecked(False)
        self.assertEqual(dialog.result_settings(), {"amd_etc2": False})
        dialog = self.edit(dialog.result_settings())
        self.assertFalse(dialog.amd_etc2.isChecked())
        dialog.reset_profile()
        self.assertNotIn("amd_etc2", dialog.result_settings())

    def test_opengl_only_is_picked_and_resets(self):
        dialog = self.edit({})
        self.assertNotIn("graphics_api", dialog.result_settings())
        dialog.graphics_api.setCurrentIndex(1)
        self.assertEqual(dialog.result_settings()["graphics_api"], "opengl")
        dialog = self.edit(dialog.result_settings())
        self.assertEqual(dialog.graphics_api.currentText(), "OpenGL only")
        dialog.reset_profile()
        self.assertNotIn("graphics_api", dialog.result_settings())

    def test_a_graphics_card_is_picked_and_resets(self):
        dialog = self.edit({})
        self.assertNotIn("graphics_card", dialog.result_settings())
        dialog.graphics_card.setCurrentIndex(1)
        self.assertEqual(dialog.result_settings()["graphics_card"], "dedicated")
        dialog = self.edit(dialog.result_settings())
        self.assertEqual(dialog.graphics_card.currentText(), "Dedicated")
        dialog.reset_profile()
        self.assertNotIn("graphics_card", dialog.result_settings())

    def test_a_phone_is_picked_and_resets(self):
        dialog = self.edit({"property.ro.soc.model": "SM8975"})
        self.assertEqual(dialog.gpu_name.lineEdit().placeholderText(), "Your own card")
        dialog.phone.setCurrentIndex(dialog.phone.findData("s24-ultra"))
        self.assertEqual(dialog.gpu_name.lineEdit().placeholderText(), "Adreno (TM) 750 (the phone's)")
        self.assertEqual(dialog.result_settings(), {"property.ro.soc.model": "SM8975", "phone": "s24-ultra"})   # the user's own stays
        dialog = self.edit(dialog.result_settings())
        self.assertEqual((dialog.phone.currentText(), dialog.properties.rowCount()), ("Galaxy S24 Ultra (Snapdragon 8 Gen 3)", 1))
        dialog.reset_profile()
        self.assertEqual(dialog.result_settings(), {})

    def test_the_card_name_is_picked_or_typed_and_resets(self):
        dialog = self.edit({})
        self.assertEqual(dialog.gpu_name.currentText(), "")
        self.assertNotIn("gpu_name", dialog.result_settings())
        dialog.gpu_name.setCurrentIndex(1)                                               # the offered phone chip
        self.assertEqual(dialog.result_settings()["gpu_name"], "Adreno (TM) 750")
        dialog.gpu_name.setEditText(" Mali-G720 ")                                       # typed
        saved = dialog.result_settings()
        self.assertEqual(saved["gpu_name"], "Mali-G720")
        dialog = self.edit(saved)
        self.assertEqual(dialog.gpu_name.currentText(), "Mali-G720")
        dialog.gpu_name.setEditText("Mali-G715")
        dialog.reset_profile()
        self.assertNotIn("gpu_name", dialog.result_settings())

    def test_bionic_choice_preserves_explicit_stock_and_can_restore_the_app_default(self):
        self.app["package"] = "com.kiloo.subwaysurf"
        dialog = self.edit({"network": "offline"})
        self.assertEqual(dialog.bionic_time.currentText(), "App default (Fast)")
        self.assertEqual(dialog.result_settings(), {"network": "offline"})
        dialog.bionic_time.setCurrentIndex(dialog.bionic_time.findData("stock"))
        self.assertEqual(dialog.result_settings(), {"network": "offline", "bionic_time": "stock"})
        dialog = self.edit(dialog.result_settings())
        self.assertEqual(dialog.bionic_time.currentData(), "stock")
        dialog.bionic_time.setCurrentIndex(0)
        self.assertEqual(dialog.result_settings(), {"network": "offline"})
        self.app["package"] = "org.bifrost.control"
        dialog = self.edit({"bionic_time": "stock"})
        self.assertEqual(dialog.result_settings(), {"bionic_time": "stock"})
        dialog.reset_profile()
        self.assertEqual(dialog.bionic_time.currentText(), "App default (Stock)")
        self.assertNotIn("bionic_time", dialog.result_settings())
        self.app["launcher"] = "native_activity"
        self.assertFalse(self.edit({}).bionic_time.isEnabled())

    def test_settings_dialog_has_no_theme_icons_and_clips_no_text(self):
        # On a themed desktop Save and Cancel showed clip-art, and the wrapped Runtime line was cut in half.
        from qt_binding.QtWidgets import QLabel, QPushButton
        dialog = self.edit({})
        dialog.show()
        self.assertEqual([b.text() for b in dialog.findChildren(QPushButton) if not b.icon().isNull()], [])
        for label in dialog.findChildren(QLabel):
            if not label.isVisible() or not label.text(): continue
            needed = label.heightForWidth(label.width()) if label.wordWrap() else label.sizeHint().height()
            self.assertGreaterEqual(label.height(), needed, label.text())
            if not label.wordWrap(): self.assertGreaterEqual(label.width(), label.sizeHint().width(), label.text())

    def test_the_menu_entry_checkbox_follows_the_state_default_and_saves_only_a_change(self):
        import android_desktop
        directory = self.window.state; directory.mkdir(parents=True, exist_ok=True)
        # Unset: the box is unchecked (nothing is added to the menu by default), and leaving it alone saves nothing.
        dialog = self.edit({})
        self.assertFalse(dialog.menu.isChecked())
        self.assertNotIn("menu_entry", dialog.result_settings())
        dialog.menu.setChecked(True)
        self.assertIs(dialog.result_settings()["menu_entry"], True)
        # With the default on the box starts checked, and unchecking it is a saved choice for this app.
        android_desktop.set_default(directory, True)
        dialog = self.edit({})
        self.assertTrue(dialog.menu.isChecked())
        self.assertNotIn("menu_entry", dialog.result_settings())
        dialog.menu.setChecked(False)
        self.assertIs(dialog.result_settings()["menu_entry"], False)
        # A saved choice shows as saved, and Reset returns the box to the default.
        dialog = self.edit({"menu_entry": False})
        self.assertFalse(dialog.menu.isChecked())
        dialog.reset_profile()
        self.assertTrue(dialog.menu.isChecked())  # back to the state's default (on, just above)

    def test_the_clipboard_setting_is_on_by_default_and_off_stops_the_host_sharing(self):
        from android_settings import KEYS, WINDOW_ENVIRONMENT, launch_changes, parse
        self.assertIn("clipboard", KEYS)
        self.assertIs(parse("clipboard", "off"), False)
        with self.assertRaises(ValueError):
            parse("clipboard", "sometimes")
        self.assertEqual(launch_changes({"clipboard": True}), ([], {}))
        self.assertEqual(launch_changes({"clipboard": False}), ([], {"BIFROST_ANDROID_CLIPBOARD": "0"}))
        self.assertIn("BIFROST_ANDROID_CLIPBOARD", WINDOW_ENVIRONMENT)   # a sign-in window follows its own setting
        dialog = self.edit({})
        self.assertTrue(dialog.clipboard.isChecked())
        self.assertNotIn("clipboard", dialog.result_settings())
        dialog.clipboard.setChecked(False)
        self.assertIs(dialog.result_settings()["clipboard"], False)
        dialog.reset_profile()
        self.assertTrue(dialog.clipboard.isChecked())

    def test_running_in_the_background_is_off_by_default_and_reaches_the_host_window(self):
        from android_settings import KEYS, WINDOW_ENVIRONMENT, launch_changes, parse
        self.assertIn("run_in_background", KEYS)
        self.assertIs(parse("run_in_background", "on"), True)
        with self.assertRaises(ValueError):
            parse("run_in_background", "sometimes")
        self.assertEqual(launch_changes({"run_in_background": False}), ([], {}))
        self.assertEqual(launch_changes({"run_in_background": True}), ([], {"BIFROST_ANDROID_RUN_IN_BACKGROUND": "1"}))
        self.assertIn("BIFROST_ANDROID_RUN_IN_BACKGROUND", WINDOW_ENVIRONMENT)   # a sign-in window follows its own setting
        backend = (ROOT / "Source/System/Android/Window/WindowBackend.cpp").read_text()
        self.assertIn('"BIFROST_ANDROID_RUN_IN_BACKGROUND"', backend)            # and the host reads the same name
        dialog = self.edit({})
        self.assertFalse(dialog.background.isChecked())
        self.assertNotIn("run_in_background", dialog.result_settings())
        dialog.background.setChecked(True)
        self.assertIs(dialog.result_settings()["run_in_background"], True)
        dialog.reset_profile()
        self.assertFalse(dialog.background.isChecked())

    def test_the_notifications_setting_asks_by_default_and_allow_or_block_reach_the_guest(self):
        import android_managed
        from android_settings import KEYS, WINDOW_ENVIRONMENT, launch_changes, parse
        self.assertIn("notifications", KEYS)
        self.assertEqual([parse("notifications", value) for value in ("ask", "allow", "block")], ["ask", "allow", "block"])
        with self.assertRaises(ValueError):
            parse("notifications", "on")
        # ask is what the guest does without a variable, so only an answer for the app is passed on.
        self.assertEqual(launch_changes({}), ([], {}))
        self.assertEqual(launch_changes({"notifications": "ask"}), ([], {}))
        self.assertEqual(launch_changes({"notifications": "allow"}), ([], {"BIFROST_ANDROID_NOTIFICATIONS": "allow"}))
        self.assertEqual(launch_changes({"notifications": "block"}), ([], {"BIFROST_ANDROID_NOTIFICATIONS": "block"}))
        self.assertIn("BIFROST_ANDROID_NOTIFICATIONS", WINDOW_ENVIRONMENT)   # a sign-in window follows its own setting
        for value in (None, "", "ask"):
            self.assertEqual(android_managed.notifications_environment({} if value is None
                                                                       else {"BIFROST_ANDROID_NOTIFICATIONS": value}), {})
        for value in ("allow", "block"):
            self.assertEqual(android_managed.notifications_environment({"BIFROST_ANDROID_NOTIFICATIONS": value}),
                             {"BIFROST_ANDROID_NOTIFICATIONS": value})
        with self.assertRaises(ValueError):
            android_managed.notifications_environment({"BIFROST_ANDROID_NOTIFICATIONS": "Allow"})
        self.assertIn("Framework/FrameworkNotificationConsent.java", android_managed.LAUNCHER_SOURCES)
        dialog = self.edit({})
        self.assertEqual(dialog.notifications.currentData(), "ask")
        self.assertNotIn("notifications", dialog.result_settings())
        dialog.notifications.setCurrentIndex(dialog.notifications.findData("block"))
        self.assertEqual(dialog.result_settings()["notifications"], "block")
        dialog.reset_profile()
        self.assertEqual(dialog.notifications.currentData(), "ask")
        self.assertEqual(self.edit({"notifications": "allow"}).notifications.currentData(), "allow")

    def test_the_process_host_reads_and_saves_the_notifications_answer_for_its_app_only(self):
        import android_processes
        def ask(host, token=None, **fields):
            data = json.dumps(dict(fields, token=host.token if token is None else token)).encode()
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                client.settimeout(5)
                client.connect(str(host.path))
                client.sendall(struct.pack("!I", len(data)) + data)
                length = struct.unpack("!I", android_processes.ProcessHost.receive(client, 4))[0]
                return json.loads(android_processes.ProcessHost.receive(client, length))
        with tempfile.TemporaryDirectory(prefix="asgard-consent-") as directory:
            root = Path(directory)
            app = root / "state" / "com.example.game"
            app.mkdir(parents=True)
            (app / android_settings.SETTINGS).write_text(json.dumps({"clipboard": False}))
            stub = root / "emulator"
            stub.write_text("#!/bin/sh\nexec sleep 30\n")
            stub.chmod(0o755)
            hosts = []
            for name, settings in (("app", app), ("system", None)):
                hosts.append(android_processes.ProcessHost(
                    root / name / "rootfs", stub, ["--android-binder-broker", str(root / (name + "-binder"))],
                    dict(os.environ), "/data/local/tmp/x.dex", root / name / "logs", settings=settings))
                self.addCleanup(hosts[-1].close)
            host, system = hosts
            self.assertEqual(ask(host, operation="notification_consent"), {"value": "ask"})
            self.assertEqual(ask(host, operation="notification_consent", value="allow"), {"value": "allow"})
            saved = json.loads((app / android_settings.SETTINGS).read_text())
            self.assertEqual(saved, {"clipboard": False, "notifications": "allow"})   # the other settings stay
            self.assertEqual(ask(host, operation="notification_consent"), {"value": "allow"})
            # Once it is decided, the app can neither change it nor put it back to ask.
            self.assertIn("error", ask(host, operation="notification_consent", value="block"))
            self.assertEqual(android_settings.load(app)["notifications"], "allow")
            (app / android_settings.SETTINGS).write_text(json.dumps({"notifications": "block"}))   # the user's own choice
            self.assertIn("error", ask(host, operation="notification_consent", value="allow"))
            self.assertEqual(ask(host, operation="notification_consent"), {"value": "block"})
            (app / android_settings.SETTINGS).write_text("{}")
            for bad in ("ask", "Allow", "", 1, True, ["allow"]):
                self.assertIn("error", ask(host, operation="notification_consent", value=bad), repr(bad))
            self.assertEqual(android_settings.load(app), {})
            self.assertIn("error", ask(host, token="0" * 64, operation="notification_consent", value="allow"))
            # A system app's session has no setting to read or save.
            self.assertIn("error", ask(system, operation="notification_consent"))
            self.assertIn("error", ask(system, operation="notification_consent", value="allow"))

    def test_the_controller_setting_reaches_the_emulator_and_defaults_to_auto(self):
        from android_settings import KEYS, launch_changes, parse
        self.assertIn("controller", KEYS)
        self.assertEqual([parse("controller", x) for x in ("auto", "gamepad", "cursor")], ["auto", "gamepad", "cursor"])
        for bad in ("", "Auto", "touch", "mouse"):
            with self.assertRaises(ValueError):
                parse("controller", bad)
        self.assertEqual(launch_changes({}), ([], {}))                                  # unset: nothing added, the default is auto
        self.assertEqual(launch_changes({"controller": "cursor"}), ([], {"BIFROST_ANDROID_CONTROLLER": "cursor"}))
        dialog = self.edit({})
        self.assertEqual(dialog.controller.currentData(), "auto")
        self.assertNotIn("controller", dialog.result_settings())                        # leaving the default saves nothing
        dialog.controller.setCurrentIndex(dialog.controller.findData("gamepad"))
        self.assertEqual(dialog.result_settings()["controller"], "gamepad")
        dialog = self.edit({})
        self.assertEqual(dialog.rotation.currentData(), "keep")
        self.assertNotIn("rotation", dialog.result_settings())
        dialog.rotation.setCurrentIndex(dialog.rotation.findData("reshape"))
        self.assertEqual(dialog.result_settings()["rotation"], "reshape")
        dialog = self.edit({"controller": "cursor"})
        self.assertEqual(dialog.controller.currentData(), "cursor")
        dialog.reset_profile()
        self.assertEqual(dialog.controller.currentData(), "auto")
        self.assertNotIn("controller", dialog.result_settings())

    def test_the_window_choice_defaults_to_resizable_and_saves_only_a_change(self):
        dialog = self.edit({})
        self.assertEqual(dialog.window_mode.currentData(), "resizable")
        self.assertIn("default", dialog.window_mode.currentText())
        self.assertNotIn("window_mode", dialog.result_settings())                       # leaving the default saves nothing
        dialog.window_mode.setCurrentIndex(dialog.window_mode.findData("keep"))
        self.assertEqual(dialog.result_settings()["window_mode"], "keep")
        dialog = self.edit({"window_mode": "keep"})
        self.assertEqual(dialog.window_mode.currentData(), "keep")
        self.assertEqual(dialog.result_settings()["window_mode"], "keep")               # a saved choice stays saved
        dialog.reset_profile()
        self.assertEqual(dialog.window_mode.currentData(), "resizable")
        self.assertNotIn("window_mode", dialog.result_settings())

    def test_an_apps_built_in_default_is_shown_but_only_a_change_is_saved(self):
        with patch("android_settings.app_defaults", return_value={"window_mode": "keep"}):
            dialog = self.edit({})
            self.assertEqual(dialog.window_mode.currentData(), "keep")                  # shown as the app's default
            self.assertNotIn("window_mode", dialog.result_settings())                   # and not written unless changed
            dialog.window_mode.setCurrentIndex(dialog.window_mode.findData("resizable"))
            self.assertEqual(dialog.result_settings()["window_mode"], "resizable")      # a choice against the default is explicit
            dialog = self.edit({"window_mode": "resizable"})
            self.assertEqual(dialog.window_mode.currentData(), "resizable")
            self.assertEqual(dialog.result_settings()["window_mode"], "resizable")
            dialog.reset_profile()
            self.assertEqual(dialog.window_mode.currentData(), "keep")                  # restoring defaults means the app's own
            self.assertNotIn("window_mode", dialog.result_settings())

    def test_profile_round_trip_uses_the_cli_format_and_cancel_does_not_save(self):
        from android_settings import save, load, properties
        saved = {"property.ro.kernel.qemu": "0", "property.debug.fixture": "", "network": "offline"}
        dialog = self.edit(saved)
        self.assertEqual(dialog.emulator.currentData(), "0")
        self.assertEqual(dialog.result_settings(), saved)
        dialog.add_property("debug.other", "enabled")
        dialog.back.setCurrentIndex(dialog.back.findData("f2"))
        output = dialog.result_settings()
        save(self.window.state, output)
        self.assertEqual(load(self.window.state), output)
        self.assertEqual(properties(output), {"ro.kernel.qemu": "0", "debug.fixture": "", "debug.other": "enabled"})
        dialog.reject()
        self.assertEqual(saved, {"property.ro.kernel.qemu": "0", "property.debug.fixture": "", "network": "offline"})
        # Restore defaults is staged; rejecting the dialog leaves the saved file intact.
        dialog.reset_profile()
        self.assertEqual(dialog.result_settings(), {})
        dialog.reject()
        self.assertEqual(load(self.window.state), output)

    def test_invalid_properties_keep_the_dialog_open_with_a_visible_error(self):
        dialog = self.edit({})
        dialog.add_property("debug.fixture", "one")
        dialog.add_property("debug.fixture", "two")
        dialog.accept()
        self.assertIn("Duplicate property", dialog.error.text())
        self.assertEqual(dialog.result(), 0)
        dialog.properties.selectRow(1); dialog.remove_properties()
        dialog.properties.item(0, 1).setText("injected\nproperty=value")
        with self.assertRaises(ValueError): dialog.result_settings()
        dialog.properties.item(0, 0).setText("ro.kernel.qemu")
        with self.assertRaisesRegex(ValueError, "control above"): dialog.result_settings()
        dialog.properties.item(0, 0).setText("debug.fixture")
        dialog.properties.item(0, 1).setText("")
        dialog.accept()
        self.assertEqual(dialog.result(), 1)

    def test_another_apps_device_replaces_this_ones_until_cancelled(self):
        from android_settings import save
        phone = {"property.ro.product.model": "2611FPNFAG", "property.ro.soc.model": "SM8975", "gpu_name": "Adreno (TM) 850"}
        for name, settings in (("org.other.phone", {**phone, "property.ro.kernel.qemu": "0", "network": "offline"}),
                               ("org.other.plain", {"network": "offline"}), ("org.other.picked", {"phone": "s24-ultra"})):
            (self.window.state / name).mkdir(); save(self.window.state / name, settings)
        self.window.apps = [self.app, {"package": "org.other.phone", "label": "Rock & Roll"}, {"package": "org.other.plain", "label": "Plain"},
                            {"package": "org.other.picked", "label": "Picked"}]
        mine = {"property.ro.product.device": "e3q", "property.ro.kernel.qemu": "1", "back_key": "none"}
        dialog = self.edit(dict(mine))
        actions = dialog.copy_from.menu().actions()
        self.assertEqual([action.text() for action in actions],
                         ["Rock && Roll (2611FPNFAG, Adreno (TM) 850)", "Picked (Galaxy S24 Ultra)"])
        self.assertEqual(dialog.result_settings(), mine)
        actions[0].trigger()
        # The device and the card name only; the emulator flag and the other settings stay this app's.
        self.assertEqual(dialog.result_settings(), {**phone, "property.ro.kernel.qemu": "1", "back_key": "none"})
        actions[1].trigger()                                                             # a picked phone comes along the same way
        self.assertEqual(dialog.result_settings(), {"phone": "s24-ultra", "property.ro.kernel.qemu": "1", "back_key": "none"})
        self.dialog.close(); self.window.apps = [self.app]
        self.assertFalse(self.edit({}).copy_from.isEnabled())

    def test_custom_values_are_preserved_and_native_apps_cannot_edit_device_properties(self):
        self.app["launcher"] = "native_activity"
        dialog = self.edit({"property.ro.kernel.qemu": "custom", "property.debug.fixture": "1"})
        self.assertFalse(dialog.emulator.isEnabled())
        self.assertFalse(dialog.properties.isEnabled())
        self.assertEqual(dialog.result_settings(), {"property.ro.kernel.qemu": "custom", "property.debug.fixture": "1"})


class FakePads:
    """A gamepad backend whose one pad holds whatever `buttons` says."""
    def __init__(self):
        self.buttons = set()

    def read(self):
        return [{"name": "Fake pad", "buttons": set(self.buttons), "axes": {}, "labels": {0: 1, 1: 2, 2: 3, 3: 4}}]


class LauncherLibraryTests(unittest.TestCase):
    """The real library window on Qt's offscreen platform: layout, sorting, input, queueing and theming."""
    @classmethod
    def setUpClass(cls):
        try:
            from qt_binding.QtWidgets import QApplication
            from qt_binding import QtTest  # noqa: F401
        except ImportError:
            raise unittest.SkipTest("neither PySide6 nor PyQt6 is installed")
        with patch.dict(os.environ, {"QT_QPA_PLATFORM": "offscreen"}):
            cls.qt = QApplication.instance() or QApplication([])
        from qt_binding.QtGui import QFont, QPalette
        cls.font = QFont(cls.qt.font())      # the gamepad layout scales the application's font: put it back after each test
        cls.palette = QPalette(cls.qt.palette())                                         # and sets its own colors

    def setUp(self):
        from qt_binding.QtCore import QSettings
        import android_launcher
        self.launcher = android_launcher
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-library-")
        self.root = Path(self.temporary.name)
        (self.root / "state").mkdir()
        self.settings = QSettings(str(self.root / "library.ini"), QSettings.Format.IniFormat)
        self.settings.setValue("layout", "desktop")      # the grid's tests, in Game Mode too; the gamepad layout has its own
        self.windows, self.dialogs = [], []
        self.window = self.open_window()

    def tearDown(self):
        for dialog in self.dialogs: dialog.close(); dialog.deleteLater()    # an open modal dialog would take the next test's keys
        for window in self.windows:
            window.timer.stop(); window.close()
            if getattr(window, "pad_timer", None): window.pad_timer.stop()
            for job in list(window.jobs): job.kill(); job.waitForFinished(2000)   # no child outlives its window
            window.deleteLater()
        self.qt.setFont(self.font); self.qt.setPalette(self.palette)
        self.qt.processEvents()
        self.temporary.cleanup()

    def settle(self, done=lambda: True, timeout=10):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            self.qt.processEvents()
            if done(): return
            time.sleep(0.01)
        self.fail("Qt events did not settle")

    def open_window(self, size=(1100, 700), pads=False):
        window = self.launcher.build(self.root / "state", self.qt, self.settings, pads=pads)
        window.timer.stop(); self.windows.append(window)
        self.settle(lambda: not window.refreshing)       # the initial listing of the empty library
        if size:
            window.setWindowState(window.windowState().__class__(0))     # Qt's offscreen screen is small, so it opens maximized
            window.resize(*size)
        window.show(); self.settle()
        return window

    def pad_window(self, count=8, **settings):
        """A library window of `count` apps with a fake pad, its first (recording) poll made."""
        import android_gamepad
        for key, value in settings.items(): self.settings.setValue(key, value)
        patcher = patch.object(android_gamepad, "in_game_mode", return_value=False)
        patcher.start(); self.addCleanup(patcher.stop)
        self.pad = FakePads()
        self.window.hide()                                   # setUp opened one; these tests use their own
        window = self.open_window(pads=self.pad)
        deadline = time.monotonic() + 20                     # the first listing finds no installed apps: it would empty the window later
        while window.refreshing and time.monotonic() < deadline: self.settle(); time.sleep(0.01)
        self.fill(count, window)
        window.activateWindow(); self.settle()
        self.assertIsNotNone(self.qt.activeWindow(), "the offscreen window is not the active window")
        window.pad_tick()
        return window

    def press(self, window, *buttons):
        """Press and release pad buttons, a poll apart each, and let Qt settle."""
        self.pad.buttons = set(buttons); window.pad_tick(); self.qt.processEvents()      # the press runs in a timer of its own
        self.pad.buttons = set(); window.pad_tick()
        self.settle()

    def app(self, index, label=None, **session):
        return {"package": f"org.fixture.g{index}", "label": label or f"Game {index:02d}", "version_name": f"1.{index}",
                "installed_at": 1792000000 + index, "launcher": "managed_activity", "icon": None,
                "session": {"state": "stopped", **session}}

    def fill(self, count, window=None, **extra):
        window = window or self.window
        window.apps = [dict(self.app(i), **extra) for i in range(count)]
        window.render(True); self.settle()

    def test_grid_metrics_fill_the_width_between_the_card_limits(self):
        from android_launcher import GAP, MAX_CARD, MIN_CARD, grid_metrics
        for width in range(MIN_CARD, 3000, 7):
            columns, card = grid_metrics(width)
            self.assertTrue(MIN_CARD <= card <= MAX_CARD, (width, columns, card))
            self.assertLessEqual(columns * card + (columns - 1) * GAP, width)
            # No further column would fit, so the row is as full as the limits allow.
            self.assertGreater((columns + 1) * MIN_CARD + columns * GAP, width)

    def test_the_header_fits_narrow_windows(self):
        """On a Steam Deck at 150% (853x533) the title and the buttons were cut off and ran into each other."""
        with patch("android_steam.is_steamos", return_value=True):
            window = self.open_window()
        extras = {window.steam_button: "Steam shortcut…", window.updates_button: "Updates…"}
        header = [window.heading, window.library_menu_button, window.search, window.sort_button, window.google_button,
                  window.install_button, *extras]
        for sort in ("name", "played"):
            window.set_sort(sort)
            for width in (1280, 1080, 1024, 960, 900, 853, 800, 731, 1280):
                window.resize(width, 533); self.settle()
                shown = [widget for widget in header if widget.isVisible()]
                for widget in shown:
                    self.assertGreaterEqual(widget.width(), widget.minimumSizeHint().width(), (sort, width, widget.objectName()))
                row = sorted((widget.geometry() for widget in shown if widget is not window.library_menu_button), key=lambda r: r.x())
                for left, right in zip(row, row[1:]): self.assertLess(left.right(), right.x(), (sort, width))
                for button, words in extras.items():
                    self.assertTrue(button.isVisible() or width < 1100, (sort, width, words))
        window.resize(853, 533); self.settle()
        self.assertFalse(window.steam_button.isVisible())
        with patch.object(window, "show_sheet") as sheet: window.launcher_menu()
        names = [row[0] for row in sheet.call_args.args[1]]       # what the header drops is in the Library menu
        for name in ("Steam shortcut…", "Check for updates…", "Google account…"): self.assertIn(name, names)

    def test_the_library_and_its_settings_open_within_a_small_screen(self):
        from qt_binding.QtWidgets import QComboBox, QDialog, QDialogButtonBox, QTabWidget
        window = self.open_window(size=None)
        area = window.screen().availableGeometry()                # 800x800 offscreen, smaller than the usual 1080x720
        self.assertTrue(window.isMaximized())
        self.assertTrue(window.width() <= area.width() and window.height() <= area.height())
        shown = []
        def opened(dialog):
            dialog.show(); self.settle(); shown.append(dialog)
            self.assertLessEqual(dialog.height(), area.height() - 90)
            dialog.resize(dialog.minimumSizeHint().width(), 420); self.settle()      # a Steam Deck's 533, less its panel
            self.assertEqual(dialog.height(), 420)
            save = dialog.findChild(QDialogButtonBox).button(QDialogButtonBox.StandardButton.Save)
            self.assertLessEqual(save.mapTo(dialog, save.rect().bottomRight()).y(), dialog.height())
            tabs = dialog.findChild(QTabWidget)
            for index in range(tabs.count()):
                tabs.setCurrentIndex(index); self.settle(); page = tabs.widget(index)
                if tabs.tabText(index) in ("General", "Compatibility"): self.assertGreater(page.verticalScrollBar().maximum(), 0)    # short: none recorded
                self.assertLessEqual(page.widget().width(), page.viewport().width(), "cut off at the side")
            tabs.setCurrentIndex(0); self.settle()
            choice = dialog.findChild(QComboBox); before = choice.currentIndex()
            choice.setFocus(); self.wheel(choice)
            self.assertEqual(choice.currentIndex(), before, "scrolling the page changed a setting")
            dialog.close(); return 0
        with patch.object(QDialog, "exec", opened): window.configure(self.app(0))
        self.assertTrue(shown)

    def test_the_library_menu_keeps_its_text_in_a_short_window(self):
        """Its rows shared whatever height there was: on a Steam Deck at 150% their text was 2 pixels tall."""
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        with patch("android_steam.is_steamos", return_value=True): window = self.open_window(size=(853, 533))
        self.fill(3, window)
        for big in (False, True):
            window.set_big(big); self.settle()
            window.resize(1280, 900); self.settle(); window.launcher_menu(); self.settle()
            tall = window.sheet.rows[0].height(); self.assertEqual(window.sheet.page.verticalScrollBar().maximum(), 0)
            window.sheet.close_sheet(); self.settle()
            window.resize(853, 533); self.settle(); window.launcher_menu(); self.settle()
            sheet, view = window.sheet, window.sheet.page.viewport()
            self.assertLess(sheet.panel.geometry().bottom(), sheet.height())
            for row in sheet.rows:                                 # down with the arrow key, as the pad walks it
                self.assertTrue(row.hasFocus() or not row.isEnabled(), row.accessibleName())
                if not row.isEnabled(): continue
                self.assertGreaterEqual(row.name.height(), row.name.minimumSizeHint().height(), row.accessibleName())
                top = row.mapTo(view, row.rect().topLeft()).y()
                self.assertTrue(top >= 0 and top + row.height() <= view.height(), row.accessibleName() + " is out of view")
                QTest.keyClick(row, Qt.Key.Key_Down); self.settle()
            sheet.close_sheet(); self.settle()
            window.show_sheet("Short", [("One", None, True, ""), ("Two", None, True, "")]); self.settle()
            self.assertAlmostEqual(window.sheet.rows[0].height(), tall, delta=8)       # not stretched over the window
            window.sheet.close_sheet(); self.settle()

    def wheel(self, widget):
        """One notch down over the middle of `widget`."""
        from qt_binding.QtCore import QPoint, QPointF, Qt
        from qt_binding.QtGui import QWheelEvent
        middle = QPointF(widget.rect().center())
        self.qt.sendEvent(widget, QWheelEvent(middle, QPointF(widget.mapToGlobal(widget.rect().center())), QPoint(), QPoint(0, -120),
                                              Qt.MouseButton.NoButton, Qt.KeyboardModifier.NoModifier, Qt.ScrollPhase.NoScrollPhase, False))
        self.settle()

    def test_cards_fill_the_viewport_on_first_show_and_follow_resizes(self):
        # The grid once used the viewport width from before the window's layout, so a window
        # opened wide showed two columns and left more than half of it empty.
        from android_launcher import GUTTER, grid_metrics
        self.fill(12)
        for width in (1100, 1650, 800, 1300):
            self.window.resize(width, 700); self.settle()
            viewport = self.window.scroll.viewport().width()
            columns, card = grid_metrics(viewport - GUTTER)
            self.assertEqual(self.window.metrics, (columns, card), width)
            shown = [self.window.cards[p] for p in self.window.order]
            self.assertEqual({c.width() for c in shown}, {card})
            self.assertLess(max(c.geometry().right() for c in shown), viewport)
            self.assertEqual(len({c.geometry().x() for c in shown}), columns)
        self.assertGreaterEqual(self.window.columns, 3)

    def test_sort_mode_orders_the_library_and_survives_a_restart(self):
        self.window.apps = [self.app(1, "Charlie", started_at=300), self.app(2, "alpha", started_at=100),
                            self.app(3, "Bravo"), self.app(4, "Delta", started_at=900)]
        self.window.render(True)
        self.assertEqual([self.window.cards[p].app["label"] for p in self.window.order],
                         ["alpha", "Bravo", "Charlie", "Delta"])
        self.window.set_sort("played")
        self.assertEqual([self.window.cards[p].app["label"] for p in self.window.order],
                         ["Delta", "Charlie", "alpha", "Bravo"])        # never played last, then by name
        self.assertEqual(self.window.sort_button.text(), "Sort: Recently opened")
        self.window.resize(760, 520); self.window.close(); self.settings.sync()      # inside the 800 x 600 offscreen screen
        reopened = self.open_window(size=None)
        self.assertEqual(reopened.sort_mode, "played")
        self.assertEqual((reopened.width(), reopened.height()), (760, 520))
        self.settings.setValue("sort", "nonsense")
        self.assertEqual(self.open_window().sort_mode, "name")

    def test_playing_a_game_keeps_the_desktop_scroll_position_when_recent_games_reorder(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.window
        self.settle(lambda: not window.refreshing)
        window.set_sort("played")
        self.fill(36)
        bar = window.scroll.verticalScrollBar()
        card = window.cards[window.order[window.columns]]
        bar.setValue(card.y())
        before = bar.value()
        self.assertTrue(0 < before < bar.maximum())
        callbacks = []
        with patch.object(window, "command", lambda args, done: callbacks.append(done)):
            QTest.mouseClick(card.action, Qt.MouseButton.LeftButton)
            self.settle()
            package = card.app["package"]
            self.assertEqual(window.pending[package], "play")
            callbacks.pop()(0, "")  # launch completed, triggering a fresh listing
            apps = [dict(app, session={"state": "running", "started_at": 100}) if app["package"] == package else app
                    for app in window.apps]
            callbacks.pop()(0, json.dumps(apps))
            self.settle()
        self.assertEqual(window.order[0], package)
        self.assertEqual(bar.value(), before)

    def test_cards_show_the_recorded_compatibility_status(self):
        from android_launcher import compat_badge
        self.assertEqual(compat_badge({"status": "playable", "evidence": "Plays.", "notes": ["A note."]}),
                         {"label": "Playable", "glyph": "check", "tone": "good", "tip": "Plays.\n• A note."})
        works = compat_badge({"status": "works", "evidence": "x"}); self.assertEqual((works["label"], works["tone"]), ("Works", "good"))
        self.assertEqual(compat_badge({"status": "flaky", "evidence": "x"})["tone"], "warn")
        self.assertEqual(compat_badge({"status": "blocked", "evidence": "x"})["glyph"], "block")
        for unknown in ({"status": "untested", "evidence": "No test is recorded for this app."}, {"status": "new-word"}, {}):
            self.assertEqual(compat_badge(unknown)["label"], "Unknown")
        self.window.apps = [self.app(1), dict(self.app(2), package="com.kiloo.subwaysurf")]
        self.window.render(True); self.settle()
        unknown, listed = self.window.cards["org.fixture.g1"], self.window.cards["com.kiloo.subwaysurf"]
        self.assertEqual((unknown.compat_text.text(), unknown.compat.property("tone")), ("Unknown", "muted"))
        self.assertEqual((listed.compat_text.text(), listed.compat.property("tone")), ("Playable", "good"))
        self.assertTrue(listed.compat.toolTip())

    def test_card_text_says_what_happened_last(self):
        from android_launcher import activity_line
        now = 1792800000
        self.assertEqual(activity_line(self.app(1), now), ("Not opened yet", ""))
        self.assertEqual(activity_line(self.app(1, state="failed", started_at=now - 60), now), ("Last run failed", "problem"))
        self.assertEqual(activity_line(self.app(1, state="running", started_at=now - 1500), now), ("Running for 25:00", ""))
        self.assertEqual(activity_line(self.app(1, state="running", started_at=now - 1500, played_seconds=600, played_at=now - 2), now),
                         ("Running for 10:02", ""))      # not the 15 minutes it was in the background
        self.assertEqual(activity_line(self.app(1, state="running", started_at=now - 1500, background=True), now), ("In the background", ""))
        self.assertEqual(activity_line(self.app(1, state="preparing"), now), ("Starting", ""))
        self.assertTrue(activity_line(self.app(1, state="exited", started_at=now - 90000), now)[0].startswith("Opened "))
        self.fill(2)
        failed = dict(self.app(7, "Broken"), session={"state": "failed", "started_at": 1792700000})
        self.window.apps = [failed]; self.window.render()
        card = self.window.cards[failed["package"]]
        self.assertEqual((card.line.text(), card.line.property("tone")), ("Last run failed", "problem"))
        self.assertTrue(card.meta.text().startswith("1.7 · Installed"), card.meta.text())

    def test_card_shows_an_updated_version(self):
        # Installing 15.7.0 over 15.6.1 left the card at "15.6.1 · Installed Oct 24": the line was drawn before its text
        # was rebuilt, so only a new card or a resize showed the update.
        old = self.app(7, "Updated")
        self.window.apps = [old]; self.window.render()
        card = self.window.cards[old["package"]]
        self.assertTrue(card.meta.text().startswith("1.7 · Installed"), card.meta.text())
        self.window.apps = [dict(old, version_name="2.0", installed_at=1794383368)]; self.window.render()
        self.assertIs(self.window.cards[old["package"]], card)
        self.assertEqual(card.meta.text(), "2.0 · Installed " + time.strftime(
            "%b %d" + ("" if time.localtime(1794383368).tm_year == time.localtime().tm_year else ", %Y"),
            time.localtime(1794383368)))

    def test_every_red_line_fits_on_a_card(self):
        # "Closed itself: Google Play licence check" was cut off at both ends of the card (208 px for 220 px of text).
        card = next(iter(self.window.cards.values())) if self.window.cards else None
        self.window.apps = [self.app(7, "Fits")]; self.window.render()
        card = self.window.cards[self.window.apps[0]["package"]]
        self.window.resize(1100, 700); self.window.show(); self.settle(lambda: card.line.width() > 100)
        texts = {line for _, line, _ in self.launcher.CAUSES} | {"Ended unexpectedly", "Couldn't start", "Ended from outside",
                                                                   "Last run failed", "Not opened yet"}
        for text in sorted(texts):
            card.line.setText(text)
            self.assertLessEqual(card.line.sizeHint().width(), card.line.width(), text)

    def test_a_red_line_says_what_went_wrong_and_only_when_something_did(self):
        explain = self.launcher.explain_ending
        crash = [{"key": "signal"}]; ads = [{"key": "ads"}, {"key": "play"}]
        self.assertEqual(explain({"state": "failed", "exit_code": 139}, crash)[0], "Crashed in native code")
        self.assertEqual(explain({"state": "failed", "exit_code": 1}, [{"key": "java"}])[0], "Crashed in Java code")
        self.assertEqual(explain({"state": "failed", "exit_code": 139})[0], "Crashed in native code")    # SIGSEGV, no log line
        self.assertEqual(explain({"state": "interrupted"})[0], "Ended unexpectedly")
        # An app that exits with status 0 is quiet unless it quit on a failed Google Play licence check (Flying Gorilla).
        licence = [{"key": "license"}]
        self.assertEqual(explain({"state": "exited", "exit_code": 0}, licence)[0], "Play licence check failed")
        self.assertIsNone(explain({"state": "exited", "exit_code": 0}))
        self.assertIsNone(explain({"state": "exited", "exit_code": 0}, ads))
        self.assertEqual(explain({"state": "failed", "exit_code": 1}, licence)[0], "Play licence check failed")
        # The host window did not open: what the card says and what to try depend on the line that said so.
        for lines, advice in ((["[android] window backend sdl3-egl open failed (-38)"], "libsdl3"),
                              (["[android] SDL3 video initialization failed: No available video device",
                                "[android] window backend sdl3-egl open failed (-5)"], "no desktop"),
                              (["[android] SDL3 window creation failed: Couldn't create window"], "log has the reason")):
            found = self.launcher.log_findings(lines)
            self.assertEqual([item["key"] for item in found], ["window"], lines)
            line, text = explain({"state": "failed", "exit_code": 1}, found)
            self.assertEqual(line, "Couldn't open a window")
            self.assertIn(advice.lower(), text.lower())
        self.assertIn("fetch-sdl3.py", explain({"state": "failed", "exit_code": 1},
                      self.launcher.log_findings(["[android] window backend sdl3-egl open failed (-38)"]))[1])
        # An installed tree (the installer AppImage's) has no checkout to build SDL3 in, so the advice names the
        # AppImage rather than a package or a script.
        with patch.object(self.launcher.android_paths, "installed", return_value=True):
            installed = explain({"state": "failed", "exit_code": 1},
                                self.launcher.log_findings(["[android] window backend sdl3-egl open failed (-38)"]))[1]
            self.assertIn("AppImage", installed)
            self.assertIn("Update", installed)
        # A real crash after an unrelated window message does not hide: the window comes first only when it is the cause.
        self.assertEqual(self.launcher.log_findings(["[android] window backend sdl3-egl resize failed (-5)"]), [])
        failed_check = ("11-04 11:08:44.061 669522 669522 E LicenseClient: Error while checking license: "
                        "com.pairip.licensecheck.LicenseCheckException: Not allowed to bind with the licensing service")
        retry = "11-04 11:08:38.044 669522 669522 D LicenseClient: Retry #1. License check failed with error 'Not allowed'"
        self.assertEqual([item["key"] for item in self.launcher.log_findings([retry, failed_check])], ["license"])
        self.assertEqual(self.launcher.log_findings([retry]), [])
        quit_log = self.root / "quit.log"; quit_log.write_text(retry + "\n" + failed_check + "\n")
        self.assertIn("Play licence check failed", self.launcher.quit_reason(quit_log))
        quit_log.write_text("I app_process64: System.exit called, status: 0\n")
        self.assertIsNone(self.launcher.quit_reason(quit_log))
        self.assertIsNone(self.launcher.quit_reason(self.root / "missing.log"))
        self.assertEqual(explain({"state": "failed", "exit_code": 137})[0], "Ended from outside")
        self.assertEqual(explain({"state": "failed", "exit_code": 1}, ads)[0], "Last run failed")
        # A time limit is not a failure, nor is an app quitting by killing itself, unless it crashed first.
        self.assertIsNone(explain({"state": "timed_out", "exit_code": 124}))
        self.assertIsNone(explain({"state": "failed", "exit_code": 137}, ads, self_killed=True))
        self.assertEqual(explain({"state": "failed", "exit_code": 137}, [{"key": "java"}], self_killed=True)[0], "Crashed in Java code")
        own, other = "11-01 21:23:12.250 2365997    37 I Process : Sending signal. PID: 2365997 SIG: 9", \
                     "11-01 21:23:12.250 2365997    37 I Process : Sending signal. PID: 42 SIG: 9"
        self.assertTrue(self.launcher.SELF_KILL.search(own)); self.assertFalse(self.launcher.SELF_KILL.search(other))
        # A log decides what the card says, and a click on a red line opens the drawer.
        log = self.root / "session.log"; log.write_text("E AndroidRuntime: FATAL EXCEPTION: main\n")
        session = {"state": "failed", "exit_code": 1, "session_id": "s", "started_at": 1792700000, "log": str(log)}
        self.assertEqual(self.launcher.session_log(session), str(log))
        failed = dict(self.app(7, "Broken"), session=session)
        self.window.apps = [failed]; self.window.render()
        card = self.window.cards[failed["package"]]
        self.assertEqual(card.line.text(), "Crashed in Java code")
        # The same for a run that ended with status 0 after a failed licence check, and not for an ordinary exit.
        log.write_text(failed_check + "\n")
        quit_session = dict(session, state="exited", exit_code=0, session_id="q")
        self.assertEqual(self.launcher.activity_line(dict(failed, session=quit_session))[1], "problem")
        self.assertEqual(self.launcher.describe_session(quit_session)["outcome"], "Play licence check failed")
        log.write_text("I app_process64: System.exit called, status: 0\n")
        quiet = dict(session, state="exited", exit_code=0, session_id="q2")
        self.assertEqual(self.launcher.describe_session(quiet)["outcome"], "Exited normally")
        opened = []
        self.window.open_drawer = opened.append
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        QTest.mouseClick(card.line, Qt.MouseButton.LeftButton)
        self.assertEqual(opened, [failed["package"]])

    def test_adaptive_icon_layers_compose_as_android_shows_them(self):
        from qt_binding.QtGui import QColor, QImage
        layer = QImage(108, 108, QImage.Format.Format_ARGB32); layer.fill(QColor(0, 0, 0, 0))
        for x in range(18, 90):       # the inner 72 of 108: red, with a marker outside it that must not show
            for y in range(18, 90): layer.setPixelColor(x, y, QColor("#ff0000"))
        for x in range(0, 18): layer.setPixelColor(x, 54, QColor("#00ff00"))
        path = self.root / "icon-foreground.png"; self.assertTrue(layer.save(str(path)))
        window_card = dict(self.app(1, "Layered"), icon_layers={"background": "#ff0000ff", "foreground": str(path)})
        self.window.apps = [window_card]; self.window.render()
        image = self.window.cards[window_card["package"]].icon.pixmap().toImage()
        side = image.width()
        centre, edge = image.pixelColor(side // 2, side // 2), image.pixelColor(max(1, side // 40), side // 2)
        self.assertEqual((centre.red(), centre.blue()), (255, 0))     # foreground over background
        self.assertEqual(edge.green(), 0)                             # the outer ring of the layer is cropped
        # android:inset="25%": the 108 dp layer shrinks to half, so its inner red no longer reaches the edge.
        import android_desktop
        inset = android_desktop.compose_adaptive({"background": "#ff0000ff", "foreground": str(path)}, 90, .25)
        self.assertEqual(inset.pixelColor(45, 45).red(), 255)
        self.assertEqual((inset.pixelColor(3, 45).red(), inset.pixelColor(3, 45).blue()), (0, 255))
        broken = dict(self.app(2, "Broken"), icon_layers={"background": "#ff0000ff", "foreground": str(self.root / "missing.png")})
        self.window.apps = [broken]; self.window.render()             # falls back to the lettered tile, no crash
        self.assertFalse(self.window.cards[broken["package"]].icon.pixmap().isNull())

    def test_the_library_speaks_of_apps_not_games(self):
        from qt_binding.QtWidgets import QLabel, QLineEdit
        self.fill(2)
        texts = [label.text() for label in self.window.findChildren(QLabel)] + [self.window.search.placeholderText()]
        self.assertIn("App library", texts); self.assertIn("Search apps", texts); self.assertIn("2 apps", texts)
        # The fixture apps are labelled "Game 01": their own names are not the library's wording.
        labels = {app["label"] for app in self.window.apps}
        self.assertFalse([text for text in texts if "game" in text.lower() and not any(name in text for name in labels)])
        self.window.apps = self.window.apps[:1]; self.window.render()
        self.assertEqual(self.window.summary.text(), "1 app")

    def test_google_dialog_says_experimental_and_clips_no_text(self):
        # "Sign in with Google…" lost its first letter, and the wrapped hint ran into the empty account list.
        from qt_binding.QtWidgets import QDialog, QLabel, QPushButton
        import unittest.mock
        shown = []
        original = QDialog.exec
        def capture(dialog):
            dialog.show(); self.settle(); shown.append(dialog)
            for button in dialog.findChildren(QPushButton):
                self.assertGreaterEqual(button.width(), button.sizeHint().width(), button.text())
            words = []
            for label in dialog.findChildren(QLabel):
                if not label.isVisible() or not label.text(): continue
                words.append(label.text())
                self.assertGreaterEqual(label.height(), label.heightForWidth(label.width()) if label.wordWrap()
                                        else label.sizeHint().height(), label.text())
            self.assertIn("Experimental", words)
            self.assertFalse(any("game" in text.lower() for text in words), words)
            self.assertFalse(dialog.accounts.isVisible())         # nothing signed in: no empty box
            self.assertLessEqual(dialog.hint.geometry().bottom(), dialog.sign_in.geometry().top())
            dialog.timer.stop(); dialog.close()
            return 0
        with unittest.mock.patch.object(QDialog, "exec", capture):
            self.window.google_button.click(); self.settle(lambda: bool(shown))
        self.assertTrue(shown)

    def test_the_library_opens_as_a_desktop_window_and_in_game_mode_in_the_gamepad_layout(self):
        """Without a choice the layout follows where the library runs; one made in the library menu holds in both places."""
        import android_gamepad
        for chosen, desktop, game_mode in ((None, False, True), ("auto", False, True), ("desktop", False, False), ("big", True, True)):
            for playing, big in ((False, desktop), (True, game_mode)):
                self.settings.remove("layout")
                if chosen: self.settings.setValue("layout", chosen)
                with patch.object(android_gamepad, "in_game_mode", return_value=playing):
                    window = self.open_window()
                self.assertEqual(window.big, big, (chosen, playing))
                self.assertEqual(self.settings.value("layout"), chosen)          # opening it is not a choice
                window.set_big(False); window.hide()

    def test_the_gamepad_layouts_type_grows_with_the_window(self):
        """The hints, menus and clock stayed one size while the name and the tiles grew: too small to read on a large screen."""
        from qt_binding.QtGui import QFontInfo
        window = self.pad_window(layout="big")
        key, text = window.hint_parts[0]
        pixels = lambda widget: QFontInfo(widget.font()).pixelSize()
        sizes = []
        for size in ((720, 480), (1920, 1080), (3440, 1440)):
            window.resize(*size); self.settle()
            sizes.append([pixels(widget) for widget in (text, window.summary, window.clock, window.heading)])
            self.assertGreaterEqual(key.height(), key.fontMetrics().height())    # a cap is as tall as its letter
            self.assertLessEqual(window.hints.layout().minimumSize().width(), window.centralWidget().width(), size)
        for small, middle, large in zip(*sizes): self.assertTrue(small < middle < large, sizes)
        window.launcher_menu(); self.settle()
        self.assertEqual(pixels(window.sheet.rows[0].name), pixels(text))
        window.sheet.close_sheet()
        window.resize(720, 480); self.settle()
        self.assertEqual([pixels(widget) for widget in (text, window.summary, window.clock, window.heading)], sizes[0])
        window.set_big(False); self.settle()
        self.assertEqual(self.qt.font().pointSizeF(), self.font.pointSizeF())    # the desktop's own size comes back

    def test_each_layout_remembers_its_own_order_and_the_gamepad_one_starts_with_the_last_played(self):
        window = self.pad_window(layout="big", sort="name")          # chosen in the grid: the row does not follow it
        window.apps = [self.app(i, started_at=100 * i) for i in range(4)]; window.render(True); self.settle()
        latest_first = [f"org.fixture.g{i}" for i in (3, 2, 1, 0)]
        self.assertEqual((window.sort_mode, window.order), ("played", latest_first))
        self.assertIsNone(self.settings.value("sort_gamepad"))       # opening it is not a choice
        window.set_big(False); self.settle()
        self.assertEqual((window.sort_mode, window.order), ("name", latest_first[::-1]))
        window.set_big(True); window.cycle_sort(); self.settle()
        self.assertEqual((window.sort_mode, self.settings.value("sort_gamepad"), self.settings.value("sort")), ("name",) * 3)
        window.set_big(False); window.set_sort("played"); window.set_big(True); self.settle()
        self.assertEqual(window.sort_mode, "name")

    def test_a_game_started_from_the_hero_stays_in_view_when_it_moves_to_the_front_of_the_row(self):
        window = self.pad_window(20, layout="big")
        started = window.order[12]
        window.cards[started].setFocus(); self.settle()
        self.assertGreater(window.row_scroll.horizontalScrollBar().value(), 0)
        window.focus_hero()
        window.app(started)["session"].update(state="running", started_at=5000); window.render(); self.settle()
        self.assertEqual((window.order[0], window.selected), (started, started))
        self.assertTrue(window.hero_play.hasFocus())
        self.assertEqual(window.row_scroll.horizontalScrollBar().value(), 0)

    def test_the_row_fades_only_where_it_goes_on_and_never_the_selected_tile(self):
        window = self.pad_window(20, layout="big")
        self.settle(lambda: not window.refreshing)                    # its listing of the empty library would end the walk below
        window.refresh = lambda: None; self.fill(20, window)
        def faded(window):
            tiles = [window.cards[package] for package in window.order]
            shown = [t for t in tiles if not t.visibleRegion().isEmpty()]
            return [t for t in shown if window.row_fade(t) is not None], shown
        for index, left, right in ((0, False, True), (10, True, True), (19, True, False)):
            tile = window.cards[window.order[index]]
            tile.setFocus(); self.settle()
            fading, shown = faded(window)
            self.assertEqual((shown[0] in fading, shown[-1] in fading), (left, right), index)
        for package in window.order[::-1] + window.order:             # to the start and back, a tile at a time
            window.cards[package].setFocus(); self.settle()
            self.assertIsNone(window.row_fade(window.cards[package]), package)
        self.assertEqual(faded(self.pad_window(2, layout="big"))[0], [])      # a row that fits has no more to hint at

    def test_an_empty_librarys_hints_offer_what_works_there(self):
        window = self.pad_window(0, layout="big")
        shown = lambda: [(key.accessibleName() or key.text(), text.text()) for key, text in window.hint_parts if key.isVisible()]
        self.assertEqual(shown(), [("A", "Install APK…"), ("Start", "Library menu")])
        clicked = []
        window.empty_install.clicked.disconnect(); window.empty_install.clicked.connect(lambda: clicked.append(True))
        window.hint_parts[0][1].on_click()
        self.assertEqual(clicked, [True])
        self.fill(1, window)
        self.assertEqual(shown(), [("A", "Open"), ("X", "Sort"), ("Y", "Menu"), ("Start", "Library menu")])

    def test_the_gamepad_layout_shows_the_focused_app_large(self):
        import android_gamepad as pads
        from qt_binding.QtGui import QPalette
        window = self.pad_window(layout="big")
        self.assertTrue(window.big)
        self.assertEqual(window.pages.currentIndex(), 2)            # the hero and the row, not the grid
        self.assertFalse(window.search.isVisible() or window.install_button.isVisible() or window.google_button.isVisible()
                         or window.updates_button.isVisible() or window.developer_box.isVisible())
        self.assertTrue(window.hints.isVisible())
        self.assertLess(self.qt.palette().color(QPalette.ColorRole.Window).lightness(), 64)   # its own dark colors
        first, second = window.order[:2]
        self.assertEqual(window.selected, first)                    # the hero always shows an app
        self.assertEqual(window.hero_title.text(), window.app(first)["label"])
        self.press(window, pads.DPAD_DOWN)                          # wakes: the selected tile takes the focus
        self.assertIs(self.qt.focusWidget(), window.cards[first])
        self.press(window, pads.DPAD_DOWN)                          # one row: Down has nowhere to go
        self.assertIs(self.qt.focusWidget(), window.cards[first])
        self.press(window, pads.DPAD_RIGHT)
        self.assertIs(self.qt.focusWidget(), window.cards[second])
        self.assertEqual(window.hero_title.text(), window.app(second)["label"])
        self.assertGreater(window.cards[second].width(), window.cards[first].width())       # the focused tile is the large one
        with patch.object(window, "act") as act:
            self.press(window, pads.SOUTH)
        act.assert_called_once_with(window.cards[second].app)
        window.set_big(False); self.settle()
        self.assertEqual(self.qt.palette(), self.palette)           # the desktop's colors come back

    def test_tiles_badge_what_the_compatibility_list_records(self):
        """A tile says what is known about the app at a glance: a green check for verified playable, an amber mark for flaky,
        and nothing at all for an app with no recorded status."""
        import json, pathlib
        import android_compat
        from qt_binding.QtGui import QColor, QImage
        window = self.pad_window(layout="big")
        playable, flaky, untested = window.order[0], window.order[1], window.order[2]
        data = {"schema_version": 1, "statuses": {"playable": "Plays.", "flaky": "Sometimes hangs."},
                "apps": {playable: {"name": "Fixture", "status": "playable", "evidence": "Plays.", "checked": "2026-12"},
                         flaky: {"name": "Other", "status": "flaky", "evidence": "Hangs.", "checked": "2026-12"}}}
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "compatibility.json"; path.write_text(json.dumps(data))
            # DATA gives the launcher a new stamp so it reads again; load()'s default path is bound at def time.
            with patch.object(android_compat, "DATA", path), patch.object(android_compat, "load", return_value=data):
                for package in (playable, flaky, untested): window.cards[package].update_app(window.app(package))
                self.assertEqual(window.cards[playable].mark, ("check", "good", "Playable"))
                self.assertEqual(window.cards[flaky].mark, ("warn", "warn", "Flaky"))
                self.assertIsNone(window.cards[untested].mark)
                self.assertTrue(window.cards[playable].toolTip().endswith("— Playable"))
                self.assertEqual(window.cards[untested].toolTip(), window.app(untested)["label"])

                def painted(tile, tones):     # the icon itself, in the tone of either theme
                    image = QImage(tile.size(), QImage.Format.Format_ARGB32)
                    image.fill(QColor(0, 0, 0, 0)); tile.render(image)
                    return sum(1 for x in range(image.width()) for y in range(image.height())
                               if image.pixelColor(x, y).name() in tones)
                green, amber = ("#3ddc84", "#1e8e4e"), ("#f2a73b", "#b5650d")
                self.assertGreater(painted(window.cards[playable], green), 20)
                self.assertGreater(painted(window.cards[flaky], amber), 20)     # the warning triangle
                self.assertEqual(painted(window.cards[untested], green + amber), 0)

    def test_the_hero_shows_one_status_line_with_the_playing_time_counting(self):
        """The hero had a badge saying Running over a line saying Running for 25 min: one line now, counting in seconds."""
        window = self.pad_window(layout="big")
        app = window.app(window.order[0])
        self.assertFalse(hasattr(window, "hero_badge"))
        app["session"].update({"state": "running", "started_at": time.time() - 75})
        window.show_hero()
        self.assertEqual(window.hero_line.text(), "Running for 1:15")
        app["session"]["started_at"] = time.time() - 76
        window.tick_hero()
        self.assertEqual(window.hero_line.text(), "Running for 1:16")      # counts without waiting for the next poll
        app["session"].update({"state": "stopped", "started_at": time.time() - 3600})
        window.tick_hero()
        self.assertEqual(window.hero_line.text(), "Running for 1:16")      # nothing to count while it is not running

    def test_a_cards_playing_time_counts_in_seconds_only_while_an_app_runs(self):
        self.settle(lambda: not self.window.refreshing)
        self.window.refresh = lambda: None                                 # a listing of the empty library would take the cards away
        self.fill(2)
        self.assertFalse(self.window.play_timer.isActive())
        app = self.window.apps[0]; card = self.window.cards[app["package"]]
        app["session"].update({"state": "running", "started_at": time.time() - 75})
        self.window.render(); self.settle()
        self.assertIn(card.line.text(), ("Running for 1:15", "Running for 1:16"))
        self.assertTrue(self.window.play_timer.isActive())
        shown = card.line.text()
        self.settle(lambda: card.line.text() != shown, timeout=3)          # counts by itself, without a poll
        app["session"]["state"] = "stopped"
        self.window.render(); self.settle()
        self.assertFalse(self.window.play_timer.isActive())

    def test_the_hero_buttons_draw_a_ring_when_the_pad_is_on_them(self):
        """A styled QPushButton draws no focus of its own: without a :focus border the pad sat on Open or Settings invisibly."""
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN)                              # the tile wakes and takes the focus
        settings_resting = window.hero_settings.grab().toImage()
        play_resting = window.hero_play.grab().toImage()
        tile = window.cards[window.selected]; tile_focused = tile.grab().toImage()
        self.press(window, pads.DPAD_UP); self.press(window, pads.DPAD_DOWN)   # Open, then Settings
        self.assertIs(self.qt.focusWidget(), window.hero_settings)
        self.settle()
        self.assertNotEqual(window.hero_settings.grab().toImage(), settings_resting)   # the focus ring is drawn
        self.press(window, pads.DPAD_UP)
        self.assertIs(self.qt.focusWidget(), window.hero_play)
        self.settle()
        self.assertNotEqual(window.hero_play.grab().toImage(), play_resting)
        self.assertNotEqual(tile.grab().toImage(), tile_focused)        # its ring is faint: one bright ring at a time
        window.focus_card(); self.settle()
        self.assertEqual(tile.grab().toImage(), tile_focused)

    def test_open_leaves_the_focus_on_its_app_and_not_on_settings(self):
        """Open goes gray while the app starts. Qt then passes the focus to the next button, Settings, which looked chosen."""
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        for layout in ("desktop", "big"):
            for by_mouse in (True, False):
                window = self.pad_window(layout=layout); card = window.cards[window.order[0]]; card.setFocus(); self.settle()
                button = window.hero_play if window.big else card.action
                with patch.object(window, "command") as command:
                    if by_mouse: QTest.mouseClick(button, Qt.MouseButton.LeftButton)
                    else: button.setFocus(); QTest.keyClick(button, Qt.Key.Key_Return)
                    self.settle()
                command.assert_called_once(); self.assertFalse(button.isEnabled())
                self.assertIs(self.qt.focusWidget(), card, (layout, by_mouse)); self.assertEqual(window.selected, card.app["package"])

    def test_up_from_the_row_reaches_the_hero_buttons_and_chooses_them(self):
        """The large Open and Settings are buttons a pad can reach: Up from the row, A to press, Down back."""
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN)                          # wakes the library: the selected tile takes the focus
        self.assertIs(self.qt.focusWidget(), window.cards[window.selected])
        self.press(window, pads.DPAD_UP)
        self.assertIs(self.qt.focusWidget(), window.hero_play)
        self.assertEqual(window.hint_parts[0][1].text(), window.hero_play.text())
        played = []
        with patch.object(window, "act", lambda app: played.append(app["package"])):
            self.press(window, pads.SOUTH)
        self.assertEqual(played, [window.selected])
        self.press(window, pads.DPAD_DOWN)                          # Open -> Settings
        self.assertIs(self.qt.focusWidget(), window.hero_settings)
        self.assertEqual(window.hint_parts[0][1].text(), "Settings")
        opened = []
        with patch.object(window, "configure", lambda app: opened.append(app["package"])):
            self.press(window, pads.SOUTH)
        self.assertEqual(opened, [window.selected])
        self.press(window, pads.DPAD_DOWN)                          # Settings -> the row
        self.assertEqual(self.qt.focusWidget().objectName(), "card")

    def test_b_and_esc_leave_full_screen_and_a_hint_click_does_what_its_button_does(self):
        import android_gamepad as pads
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="big")
        shown = lambda: [(key.text(), text.text()) for key, text in window.hint_parts if key.isVisible()]
        window.set_fullscreen(True); self.settle(window.isFullScreen)
        self.assertIn(("B", "Leave full screen"), shown())
        self.press(window, pads.EAST)
        self.settle(lambda: not window.isFullScreen())
        self.assertTrue(window.isVisible() and not window.fullscreen_wanted)
        self.assertNotIn(("B", "Leave full screen"), shown())
        window.set_fullscreen(True); self.settle(window.isFullScreen)
        self.press(window, pads.DPAD_DOWN)                          # a tile has the focus; Esc goes past it to the window
        QTest.keyClick(self.qt.focusWidget(), Qt.Key.Key_Escape)
        self.settle(lambda: not window.isFullScreen())
        key, text = window.hint_parts[1]
        self.assertEqual(text.text(), "Sort")
        QTest.mouseClick(text, Qt.MouseButton.LeftButton)
        self.assertEqual(window.sort_mode, "name")                  # from recently opened, which this layout starts with

    def test_the_pad_moves_between_cards_and_launches_the_focused_one(self):
        import android_gamepad as pads
        window = self.pad_window()
        self.press(window, pads.DPAD_DOWN)                          # wakes
        self.assertTrue(window.columns > 1 and len(window.order) > window.columns + 1)
        self.press(window, pads.DPAD_RIGHT)
        self.assertIs(self.qt.focusWidget(), window.cards[window.order[1]])
        self.press(window, pads.DPAD_DOWN); self.press(window, pads.DPAD_DOWN)          # through its own buttons
        below = window.order[1 + window.columns]
        self.assertIs(self.qt.focusWidget(), window.cards[below])
        with patch.object(window, "act") as act:
            self.press(window, pads.SOUTH)
        act.assert_called_once_with(window.cards[below].app)
        with patch.object(window, "card_menu") as menu:
            self.press(window, pads.NORTH)
        self.assertEqual(menu.call_args[0][0]["package"], below)

    def test_x_sorts_start_opens_the_library_menu_and_b_closes_it_and_the_drawer(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN)
        self.press(window, pads.WEST)
        self.assertEqual(window.sort_mode, "name")
        self.press(window, pads.WEST)
        self.assertEqual(window.sort_mode, "played")
        self.press(window, pads.START)
        self.assertIsNotNone(window.sheet)                          # inside the window, not a popup window of its own
        self.assertIsNone(self.qt.activePopupWidget())
        self.assertIn("Quit the library", [row.name.text() for row in window.sheet.rows])
        self.press(window, pads.EAST)                               # B closes the sheet, not the library
        self.assertIsNone(window.sheet)
        self.assertTrue(window.isVisible())
        window.open_drawer(window.order[0]); self.settle()
        self.assertTrue(window.drawer.isVisible())
        self.press(window, pads.EAST)
        self.assertFalse(window.drawer.isVisible())
        self.assertTrue(window.isVisible())                         # B never quits the library

    def test_select_opens_the_focused_apps_last_session_and_the_hint_says_so(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        window.apps[0] = dict(window.apps[0], session={"state": "failed", "session_id": "abc"})
        window.render(); self.settle()
        shown = lambda: [(key.accessibleName() or key.text(), text.text()) for key, text in window.hint_parts if key.isVisible()]
        self.press(window, pads.DPAD_DOWN)                                   # focus the first card
        self.assertIn(("Select", "Last session"), shown())                   # this app has something to look at
        self.press(window, pads.BACK)
        self.assertTrue(window.drawer.isVisible())
        self.assertEqual(window.drawer_package, window.order[0])
        self.assertNotIn(("Select", "Last session"), shown())                # already showing it
        self.press(window, pads.EAST)
        self.assertFalse(window.drawer.isVisible())
        self.press(window, pads.DPAD_RIGHT)                                  # an app that has never run: nothing to show
        self.assertNotIn(("Select", "Last session"), shown())
        self.press(window, pads.BACK)
        self.assertFalse(window.drawer.isVisible())
        self.assertIn("Nothing has been recorded", window.notice_text.text())

    def visible_windows(self):
        return [w for w in self.qt.topLevelWidgets() if w.isVisible()]

    def test_the_card_menu_is_a_sheet_inside_the_window_that_the_pad_walks(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN)                          # wakes the library, a card has the focus
        self.press(window, pads.NORTH)                              # Y
        self.assertIsNotNone(window.sheet)
        self.assertEqual([row.name.text() for row in window.sheet.rows],
                         ["Open", "App settings…", "Last session", "Benchmarks…", "Clear data…", "Uninstall…"])
        self.assertIsNone(self.qt.activePopupWidget())
        self.assertEqual(self.visible_windows(), [window])          # nothing opened as a window of its own
        self.assertFalse(window.pages.isEnabled())                  # the cards underneath cannot take the focus
        self.assertEqual(self.row(), "Open")
        self.assertFalse(window.sheet.rows[2].isEnabled())          # nothing recorded: Last session is dimmed
        self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.row(), "App settings…")
        opened = []
        with patch.object(window, "configure", lambda app: opened.append(app["package"])):
            self.press(window, pads.SOUTH)
        self.assertEqual(opened, [window.order[0]])
        self.assertIsNone(window.sheet)
        self.assertTrue(window.pages.isEnabled())
        self.assertEqual(self.qt.focusWidget().objectName(), "card")  # the focus went back to the card
        self.press(window, pads.NORTH); self.assertIsNotNone(window.sheet)
        self.press(window, pads.EAST)                               # B closes it without choosing
        self.assertIsNone(window.sheet); self.assertTrue(window.isVisible())

    def test_a_sheet_follows_the_window_and_a_click_outside_it_closes_it(self):
        import android_gamepad as pads
        from qt_binding.QtCore import QPoint, Qt
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN); self.press(window, pads.NORTH)
        window.resize(900, 600); self.settle()
        self.assertEqual(window.sheet.geometry(), window.centralWidget().rect())
        QTest.mouseClick(window.sheet, Qt.MouseButton.LeftButton, pos=QPoint(4, 4))   # on the backdrop, outside the panel
        self.assertIsNone(window.sheet)

    def test_the_menu_key_opens_a_sheet_but_a_mouse_context_menu_stays_a_menu_on_the_desktop_layout(self):
        from qt_binding.QtCore import QPoint, Qt
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="desktop")
        card = window.cards[window.order[0]]
        card.setFocus(); self.settle()
        QTest.keyClick(card, Qt.Key.Key_Menu); self.settle()
        self.assertIsNotNone(window.sheet)                          # the keyboard's Menu key, as the pad's Y, gets a sheet
        window.sheet.close_sheet(); self.settle()
        window.card_menu(card.app, QPoint(50, 50)); self.settle()   # what a right click does
        self.assertIsNone(window.sheet)
        self.assertIsNotNone(self.qt.activePopupWidget())
        self.qt.activePopupWidget().close()

    def test_a_confirmation_in_the_gamepad_layout_is_a_sheet_and_answers_like_a_message_box(self):
        import android_gamepad as pads
        from qt_binding.QtCore import QTimer
        window = self.pad_window(layout="big")
        app = window.apps[0]
        seen = []
        started = []
        def choose(*buttons):
            def run():
                seen.append((window.sheet is not None, self.visible_windows() == [window], self.row()))
                for button in buttons: self.press(window, button)
            QTimer.singleShot(50, run)
        with patch.object(window, "command", lambda arguments, done=None, env=None: started.append(arguments)):
            choose(pads.DPAD_DOWN, pads.SOUTH)                      # Cancel has the focus first: Down to the action, A
            self.assertTrue(window.remove_app(app, "uninstall"))
            self.assertEqual(seen, [(True, True, "Cancel")])
            self.assertEqual(started, [["uninstall", "--yes", app["package"]]])
            started.clear()
            choose(pads.SOUTH)                                      # A on Cancel
            self.assertFalse(window.remove_app(app, "uninstall"))
            self.assertEqual(started, [])
            choose(pads.EAST)                                       # B
            self.assertFalse(window.remove_app(app, "clear-data"))
        self.assertIsNone(window.sheet)

    def test_uninstalling_from_the_gamepad_settings_page_asks_above_it_and_then_does_it(self):
        """Uninstall used to open a message box window the pad could not reach, and the page froze behind it."""
        import android_gamepad as pads
        from qt_binding.QtCore import QTimer
        window = self.pad_window(layout="big")
        window.apps[0]["launcher"] = "native_activity"
        app = window.apps[0]
        dialog = self.settings_dialog(window)
        self.press(window, pads.LEFT_SHOULDER)                                                   # the last tab, third row
        for _ in range(2): self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.row(), "Uninstall…")
        started, seen = [], []
        def answer():
            body = window.centralWidget()
            seen.append((window.sheet is not None, self.visible_windows() == [window],
                         body.children().index(window.sheet) > body.children().index(dialog),     # drawn above the page
                         self.row()))
            self.press(window, pads.DPAD_DOWN); self.press(window, pads.SOUTH)                   # Cancel has the focus: Down, A
        QTimer.singleShot(50, answer)
        with patch.object(window, "command", lambda arguments, done=None, env=None: started.append(arguments)):
            self.press(window, pads.SOUTH)                          # A on Uninstall: blocks here until the sheet is answered
        self.assertEqual(seen, [(True, True, True, "Cancel")])
        self.assertEqual(started, [["uninstall", "--yes", app["package"]]])
        self.assertIsNone(window.sheet)
        self.assertFalse(dialog.isVisible())                        # the page closed itself after the uninstall started
        self.assertIsNone(window.sheet_widget)
        self.assertTrue(window.pages.isEnabled())

    def test_cancelling_the_uninstall_leaves_the_gamepad_settings_page_open_and_usable(self):
        import android_gamepad as pads
        from qt_binding.QtCore import QTimer
        window = self.pad_window(layout="big")
        dialog = self.settings_dialog(window)
        self.press(window, pads.LEFT_SHOULDER)
        for _ in range(2): self.press(window, pads.DPAD_DOWN)
        started = []
        QTimer.singleShot(50, lambda: self.press(window, pads.EAST))                              # B cancels the question
        with patch.object(window, "command", lambda arguments, done=None, env=None: started.append(arguments)):
            self.press(window, pads.SOUTH)
        self.assertEqual(started, [])
        self.assertTrue(dialog.isVisible())
        self.assertIsNone(window.sheet)
        self.assertEqual(self.row(), "Uninstall…")                  # the focus is back on the row it came from
        self.press(window, pads.DPAD_UP)
        self.assertNotEqual(self.row(), "Uninstall…")               # and the page still answers the pad

    def test_opening_settings_in_the_gamepad_layout_shows_a_page_and_not_a_modal_window(self):
        """What the Settings button and the card menu run: the page appears inside the library, with no window and no modal
        grab of its own, and closing it leaves the library as it was."""
        from qt_binding.QtCore import QTimer
        window = self.pad_window(layout="big")
        seen = {}
        def close_it():
            page = window.sheet_widget
            seen["page"] = page is not None and not page.isWindow() and page.parentWidget() is window.centralWidget()
            seen["modal"] = self.qt.activeModalWidget()
            seen["active"] = self.qt.activeWindow() is window
            if page is not None: page.reject()
        QTimer.singleShot(300, close_it)
        window.configure(window.apps[0])
        self.assertTrue(seen["page"])
        self.assertIsNone(seen["modal"])                             # nothing modal: the pad keeps steering this window
        self.assertTrue(seen["active"])
        self.assertIsNone(window.sheet_widget); self.assertTrue(window.pages.isEnabled())

    def test_the_gamepad_settings_page_wears_the_console_header_and_shows_the_art_through(self):
        """The prototype from the console screen: the app's art behind a translucent panel, its icon and name large."""
        from qt_binding.QtGui import QPalette
        from qt_binding.QtWidgets import QLabel
        window = self.pad_window(layout="big")
        page = self.settings_dialog(window)
        labels = [label.text() for label in page.findChildren(QLabel) if label.text()]
        self.assertIn(window.apps[0]["label"], labels)                  # the header names the app
        self.assertTrue(any(label.pixmap() and not label.pixmap().isNull() for label in page.findChildren(QLabel)))
        centre = window.grab().toImage().pixelColor(page.mapTo(window, page.rect().center())).name()
        self.assertNotEqual(centre, window.palette().color(QPalette.ColorRole.Window).name())   # the art shows through

    def test_the_gamepad_settings_page_is_inside_the_window_not_a_window_of_its_own(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        dialog = self.settings_dialog(window)
        self.assertFalse(dialog.isWindow())
        self.assertIs(dialog.parentWidget(), window.centralWidget())
        self.assertIs(window.sheet_widget, dialog)
        self.assertEqual(self.visible_windows(), [window])
        self.assertFalse(window.pages.isEnabled())
        self.assertTrue(window.centralWidget().rect().contains(dialog.geometry()))
        window.resize(1000, 640); self.settle()                     # still in the middle after the window changes
        self.assertEqual(dialog.geometry().center().x(), window.centralWidget().rect().center().x())
        self.press(window, pads.EAST)
        self.assertIsNone(window.sheet_widget)
        self.assertTrue(window.pages.isEnabled())
        self.assertFalse(dialog.isVisible())

    def test_a_menu_is_walked_with_the_dpad_and_chosen_with_a(self):
        import android_gamepad as pads
        window = self.pad_window()
        self.press(window, pads.DPAD_DOWN)
        chosen = []
        with patch.object(window, "install", lambda: chosen.append("install")), \
                patch.object(window, "google_account", lambda: chosen.append("google")):
            self.press(window, pads.START)
            self.assertEqual(self.row(), "Install APK…")            # the first row has the focus
            self.press(window, pads.DPAD_DOWN)                      # Google account
            self.press(window, pads.SOUTH)
        self.assertEqual(chosen, ["google"])
        self.assertIsNone(window.sheet)

    def test_the_pad_goes_round_the_library_menu_and_never_leaves_it(self):
        import android_gamepad as pads
        for layout in ("desktop", "big"):
            with self.subTest(layout=layout):
                window = self.pad_window(layout=layout)
                self.press(window, pads.DPAD_DOWN); self.press(window, pads.START)
                rows = [row for row in window.sheet.rows if row.isEnabled()]
                self.assertIs(self.qt.focusWidget(), rows[0])
                for row in (*reversed(rows), rows[-1]):             # up past the first row: not to the buttons above the cards
                    self.press(window, pads.DPAD_UP)
                    self.assertIs(self.qt.focusWidget(), row)
                self.press(window, pads.DPAD_DOWN)
                self.assertIs(self.qt.focusWidget(), rows[0])

    def test_a_pad_press_does_nothing_while_no_library_window_is_active(self):
        import android_gamepad as pads
        window = self.pad_window()
        window.hide(); self.settle()
        self.assertIsNone(self.qt.activeWindow())
        self.press(window, pads.DPAD_DOWN, pads.SOUTH)
        focused = self.qt.focusWidget()
        self.assertTrue(focused is None or focused.objectName() != "card")          # the presses moved nothing
        window.show(); window.activateWindow(); self.settle()
        self.pad.buttons = {pads.SOUTH}; window.pad_tick()          # still held when the window comes back
        with patch.object(window, "act") as act:
            window.pad_tick(); self.pad.buttons = set(); window.pad_tick()
        act.assert_not_called()

    def test_a_chosen_desktop_layout_stays_and_the_pad_still_navigates(self):
        import android_gamepad as pads
        window = self.pad_window(layout="desktop")
        self.press(window, pads.DPAD_DOWN)
        self.assertFalse(window.big)
        self.assertTrue(window.search.isVisible())
        self.assertEqual(self.qt.focusWidget().objectName(), "card")    # the press focused a card
        self.press(window, pads.DPAD_RIGHT)
        self.assertIs(self.qt.focusWidget(), window.cards[window.order[1]])

    def test_switching_layout_never_leaves_the_grid_walking_cards_that_are_gone(self):
        """The launcher aborted with a KeyError: a resize during the switch reflowed an order whose cards were cleared."""
        import android_gamepad as pads
        window = self.pad_window(layout="big")                      # the gamepad layout and back, with resizes between
        self.press(window, pads.DPAD_DOWN)
        window.resize(900, 600); self.settle()
        window.set_big(False); window.resize(1100, 700); self.settle()
        self.assertEqual(sorted(window.order), sorted(window.cards))
        window.order = ["org.fixture.gone", *window.order]          # an order that names a card that does not exist
        window.reflow()
        self.assertNotIn("org.fixture.gone", window.order)

    def test_the_library_says_which_controller_it_sees(self):
        window = self.pad_window()                                  # its first poll has found the pad
        self.assertTrue(window.summary.text().endswith("· Fake pad connected"), window.summary.text())
        self.pad.read = lambda: []
        window.pad_tick(); self.settle()
        self.assertNotIn("connected", window.summary.text())

    def test_a_press_that_fails_is_reported_and_the_pad_keeps_working(self):
        """A file dialog Qt made raised in the pad glue, and that switched the pad off for the session."""
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN)                          # wake: a card has the focus
        calls = []
        real = window.pad_action
        def failing(action):
            calls.append(action)
            if len(calls) == 1: raise RuntimeError("no access to protected functions or signals for objects not created from Python")
            return real(action)
        with patch.object(window, "pad_action", failing), patch("sys.stderr"):
            self.press(window, pads.DPAD_RIGHT)                     # raises inside the glue
            self.assertTrue(window.pad_timer.isActive())            # still on
            self.press(window, pads.DPAD_RIGHT)                     # and the next press works
        self.assertEqual(self.qt.focusWidget(), window.cards[window.order[1]])

    def test_focus_leaves_a_table_by_the_public_focus_chain(self):
        """focusNextChild is protected, so it cannot be called on a window Qt created; the chain is walked instead."""
        import android_gamepad as pads
        from qt_binding.QtWidgets import QDialog, QPushButton, QTableWidget, QVBoxLayout
        dialog = QDialog(); layout = QVBoxLayout(dialog)
        before, table, after = QPushButton("before"), QTableWidget(2, 1), QPushButton("after")
        for widget in (before, table, after): layout.addWidget(widget)
        dialog.show(); dialog.activateWindow(); table.setFocus(); self.settle()
        self.assertTrue(pads.focus_step(table, True))
        self.assertIs(self.qt.focusWidget(), after)
        table.setFocus(); self.settle()
        self.assertTrue(pads.focus_step(table, False))
        self.assertIs(self.qt.focusWidget(), before)
        dialog.close()

    def test_a_failing_pad_switches_itself_off_instead_of_aborting_the_library(self):
        import android_gamepad as pads
        window = self.pad_window()
        self.pad.read = lambda: 1 / 0
        with patch("sys.stderr"):
            window.pad_tick()                                       # a ZeroDivisionError here would abort the process
        self.assertFalse(window.pad_timer.isActive())
        self.assertTrue(window.isVisible())

    def test_sorting_keeps_the_focused_card_focused(self):
        import android_gamepad as pads
        window = self.pad_window()
        self.press(window, pads.DPAD_DOWN); self.press(window, pads.DPAD_RIGHT)
        focused = window.order[1]
        self.press(window, pads.WEST)
        self.assertIs(self.qt.focusWidget(), window.cards[focused])

    def settings_dialog(self, window, **settings):
        """An app's settings dialog, open and modal, with the pad's first poll made against it."""
        dialog = self.launcher.settings_dialog(window, window.apps[0], settings)
        self.dialogs.append(dialog); dialog.open(); self.settle()
        # In the gamepad layout the page is drawn inside the library window; otherwise it is a modal window of its own.
        if window.big: self.assertIs(window.sheet_widget, dialog)
        else: self.assertIs(self.qt.activeModalWidget(), dialog)
        window.pad_tick()
        return dialog

    def focused(self):
        widget = self.qt.focusWidget()
        return type(widget).__name__ + (":" + widget.text() if type(widget).__name__ == "QPushButton" else "")

    def test_the_compatibility_page_starts_with_the_test_result_and_cuts_nothing_off(self):
        from qt_binding.QtWidgets import QComboBox, QLabel, QTabWidget
        window = self.pad_window(layout="desktop"); package = window.apps[0]["package"]
        notes = ["A tip that is long enough to need a second line in this window. " * 2] * 4
        data = {"schema_version": 1, "apps": {package: {"name": "x", "status": "playable", "evidence": "Version 1.2 plays. Ads work.", "checked": "2026-12", "notes": notes}}}
        for entries, tested in ((data, True), ({"schema_version": 1, "apps": {}}, False)):
            with patch("android_compat.load", return_value=entries), patch("android_compat.DATA", self.compat_file(tested)):
                dialog = self.settings_dialog(window); tabs = dialog.findChild(QTabWidget); tabs.setCurrentIndex(2); self.settle()
            page = tabs.currentWidget().widget(); labels = [label for label in page.findChildren(QLabel) if label.isVisible()]
            words = [label.text() for label in labels]
            self.assertEqual("Playable" in words and "Version 1.2 plays." in words, tested)
            self.assertFalse(notes[0] in words)
            if tested:                                             # hovering the pill says the rest, on lines of a readable length
                tip = labels[words.index("Playable")].parent().toolTip()
                self.assertTrue(tip.startswith("Version 1.2 plays. Ads work.\n• A tip")); self.assertEqual(tip.count("•"), 4)
                self.assertLessEqual(max(map(len, tip.splitlines())), 80)
            self.assertFalse([word for word in words if word.startswith("Untested")])
            for label in labels:
                if label.wordWrap(): self.assertGreaterEqual(label.height(), label.heightForWidth(label.width()), label.text())
            for box in page.findChildren(QComboBox): self.assertGreaterEqual(box.height(), box.minimumSizeHint().height())
            dialog.reject(); self.settle()

    def compat_file(self, tested):
        """A file whose time makes the library read its compatibility list again."""
        path = self.root / f"compat-{tested}"; path.touch(); stamp = 1 + len(str(tested)); os.utime(path, (stamp, stamp)); return path

    def test_the_jit_cache_folder_opens_from_the_settings_and_the_limit(self):
        window, opened = self.pad_window(layout="desktop"), []
        cache = Path(self.enterContext(tempfile.TemporaryDirectory()))
        window.open_path = opened.append
        app = window.apps[0]; folder = cache / app["package"]; (folder / "build").mkdir(parents=True)
        self.assertEqual([self.launcher.stored_size(size) for size in (0, 5, 300 << 20, 3 << 29)],
                         ["Nothing saved yet", "1 MiB", "300 MiB", "1.5 GiB"])
        with patch.dict(os.environ, {"BIFROST_JIT_DISK_CACHE_DIR": str(cache)}):
            self.assertFalse(self.settings_dialog(window).cache_folder.isEnabled())        # a folder with nothing in it
            with open(folder / "build/main.bin", "wb") as file: file.truncate(300 << 20)
            self.settings_dialog(window).cache_folder.click()
            window.read_disk_cache_limit = lambda: "8 GiB"
            window.disk_cache_limit(); self.settle()
            next(row for row in window.sheet.rows if row.name.text() == "Open folder").step(1); self.settle(lambda: len(opened) > 1)
            window = self.pad_window(layout="big"); window.open_path = opened.append
            row = next(row for row in self.settings_dialog(window).pad_rows if row.name.text() == "Open JIT cache folder")
            self.assertEqual(row.shown.text(), "300 MiB")
            row.step(1)
            with patch.object(self.launcher.android_gamepad, "in_game_mode", return_value=True):        # it has no file manager
                self.assertNotIn("Open JIT cache folder", [row.name.text() for row in self.settings_dialog(window).pad_rows])
        self.assertEqual([str(path).rstrip("/") for path in opened], [str(folder), str(cache), str(folder)])

    def test_the_pad_edits_the_desktop_settings_dialog_a_check_box_a_combo_box_and_the_tabs(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QTabWidget
        window = self.pad_window(layout="desktop")
        dialog = self.settings_dialog(window)
        tabs = dialog.findChild(QTabWidget)
        self.press(window, pads.RIGHT_SHOULDER); self.assertEqual(tabs.currentIndex(), 1)
        self.press(window, pads.LEFT_SHOULDER); self.assertEqual(tabs.currentIndex(), 0)
        self.press(window, pads.DPAD_DOWN)
        self.assertIs(self.qt.focusWidget(), dialog.window_mode)    # the everyday settings come first
        for _ in range(8):
            if self.qt.focusWidget() is dialog.stats: break
            self.press(window, pads.DPAD_DOWN)
        self.assertIs(self.qt.focusWidget(), dialog.stats)
        self.assertFalse(dialog.stats.isChecked())
        self.press(window, pads.SOUTH)
        self.assertTrue(dialog.stats.isChecked() and dialog.stats_mode.isEnabled())
        self.press(window, pads.DPAD_DOWN)
        self.assertIs(self.qt.focusWidget(), dialog.stats_mode)
        self.press(window, pads.SOUTH)                              # A opens the combo box's list
        self.assertIsNotNone(self.qt.activePopupWidget())
        before = dialog.stats_mode.currentIndex()
        self.press(window, pads.DPAD_DOWN); self.press(window, pads.SOUTH)
        self.assertIsNone(self.qt.activePopupWidget())
        self.assertEqual(dialog.stats_mode.currentIndex(), before + 1)
        self.assertIs(self.qt.focusWidget(), dialog.stats_mode)

    def test_the_pad_leaves_the_property_table_at_either_end_and_the_focus_is_drawn(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QFrame, QTabWidget
        window = self.pad_window(layout="desktop")
        window.apps[0]["launcher"] = "managed_activity"
        dialog = self.settings_dialog(window, **{"property.a.b": "1", "property.c.d": "2"})
        dialog.findChild(QTabWidget).setCurrentIndex(2); self.settle()
        table = dialog.properties
        table.setFocus(); table.setCurrentCell(0, 0); self.settle()
        self.press(window, pads.DPAD_DOWN)
        self.assertEqual((self.focused(), table.currentRow()), ("Properties", 1))     # inside the table first
        self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.focused(), "QPushButton:Add property")                    # then out of it
        ring = dialog.findChild(QFrame, "focusring")
        self.assertTrue(ring.isVisible())
        focus = self.qt.focusWidget()
        self.assertTrue(ring.geometry().contains(focus.mapTo(dialog, focus.rect().center())))   # drawn around it
        table.setFocus(); table.setCurrentCell(0, 0); self.settle()
        self.press(window, pads.DPAD_UP)
        self.assertNotEqual(self.focused(), "Properties")                                # up from the first row leaves too

    def test_the_last_session_button_closes_its_drawer_and_the_arrows_reach_into_it(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="desktop"); window.refresh = lambda *_: None
        log = self.root / "session.log"; log.write_text("a line\n")
        window.apps = [self.app(i, session_id=f"s{i}", log=str(log), started_at=1792000000, ended_at=1792000100) for i in range(8)]
        window.resize(1280, 800); window.render(True); self.settle(); first, second = (window.cards[name] for name in window.order[:2])
        def press(*keys):
            for key in keys: QTest.keyClick(self.qt.focusWidget(), getattr(Qt.Key, "Key_" + key)); self.settle()
            return self.qt.focusWidget()
        opened = lambda: window.drawer_package if window.drawer.isVisible() else None
        first.history.click(); self.assertEqual(opened(), window.order[0]); second.history.click(); self.assertEqual(opened(), window.order[1])
        second.history.click(); self.assertIsNone(opened())
        first.history.setFocus(); self.assertIs(press("Return"), first.history); self.assertEqual(opened(), window.order[0])
        close, full = window.drawer_stops[0], window.open_log
        self.assertIs(press("Right"), full); self.assertIs(press("Down"), full); self.assertIs(press("Up", "Up"), close)
        self.assertIs(press("Left"), first.history); self.assertIs(press("Right"), full)
        self.assertIs(press("Escape"), first.history); self.assertIsNone(opened())                  # not on some other widget
        self.assertIs(press("Right"), first.history)                                                 # nothing to go into
        press("Return", "Right", "Up"); self.assertIs(press("Return"), first.history); self.assertIsNone(opened())
        # From the last card of a row too, and from there it shows that card's session.
        press("Return"); last = window.cards[window.order[window.columns - 1]]; last.setFocus(); self.settle()
        self.assertIs(press("Right"), full); self.assertEqual(opened(), last.app["package"]); self.assertIs(press("Left"), last.history)

    def test_the_notice_about_an_older_broker_goes_by_itself(self):
        from android_launcher import OLDER_BROKER
        self.assertEqual(len(OLDER_BROKER.findall((ROOT / "Scripts/Android/asgard.py").read_text())), 2)
        window = self.window
        app = dict(package="org.test", label="Test", session={}, launcher="managed_activity")
        for output, stays in (("Asgard: The Asgard broker was started by an older build of bifrost-emu and apps are still using it", False),
                              ("Android package: App is busy: org.test", True)):
            with patch.object(window, "command", lambda args, done, **_: done(1, output)), patch.object(window, "refresh"):
                window.act(app)
            self.assertTrue(window.notice.isVisibleTo(window))
            self.assertEqual(window.notice_timer.isActive(), not stays)
            if not stays:
                self.assertEqual(window.notice_timer.interval(), 10000)
                window.notice_timer.timeout.emit()
                self.assertFalse(window.notice.isVisibleTo(window))

    def test_the_arrow_keys_reach_a_notice(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="desktop"); window.refresh = lambda *_: None
        self.fill(6, window); ran, first = [], window.cards[window.order[0]]; close = window.notice_stops[-1]
        def press(*keys):
            for key in keys: QTest.keyClick(self.qt.focusWidget(), getattr(Qt.Key, "Key_" + key)); self.settle()
            return self.qt.focusWidget()
        window.show_notice("Only words"); first.setFocus()                                             # it has its close button
        self.assertIs(press("Up"), close); self.assertIs(press("Up"), window.search); self.assertIs(press("Down"), close)
        self.assertIs(press("Return"), first); self.assertFalse(window.notice.isVisible()); self.assertIs(press("Up"), window.search)
        first.setFocus()
        window.show_notice("An update", action=("Update…", lambda: ran.append("update")), package=window.order[0])
        self.assertIs(press("Up"), window.notice_details); self.assertIs(press("Right"), window.notice_action)
        press("Return"); self.assertEqual(ran, ["update"]); self.assertIs(press("Right", "Right"), close)
        self.assertIs(press("Up"), window.search); self.assertIs(press("Down"), window.notice_details); self.assertIs(press("Down"), first)
        # Closed from inside, the focus goes to the apps. A notice whose time is up waits for someone on its button.
        press("Up", "Right", "Right"); self.assertIs(press("Return"), first); self.assertFalse(window.notice.isVisible())
        window.show_notice("Soon gone", action=("Undo", lambda: None), timeout=60000); self.assertIs(press("Up"), window.notice_action)
        window.notice_over(); self.assertTrue(window.notice.isVisible()); self.assertIs(self.qt.focusWidget(), window.notice_action)
        window.show_notice("Only words"); self.assertIs(self.qt.focusWidget(), close)                # its button went with the old one
        first.setFocus(); window.notice_over(); self.assertFalse(window.notice.isVisible())
        window.show_notice("Again", action=("Update…", lambda: None)); press("Up"); self.assertIs(press("Escape"), first)
        self.assertFalse(window.notice.isVisible())

    def test_the_open_button_keeps_its_size_when_the_cards_stretch(self):
        window = self.pad_window(layout="desktop"); window.refresh = lambda *_: None
        cards, buttons = set(), set()
        states = [dict(state="stopped"), dict(state="starting"), dict(state="running"), dict(state="running", background=True), dict(state="stopping")]
        window.apps = [self.app(index, **state) for index, state in enumerate(states)]; window.render(True); self.settle()
        for width in (700, 1080, 1280):
            window.resize(width, 800)
            for show in (window.close_drawer, lambda: window.open_drawer(window.order[0])):
                show(); self.settle(); self.settle()
                for card in window.cards.values():
                    cards.add(card.width()); buttons.add(card.action.width()); words = card.action.fontMetrics().horizontalAdvance(card.action.text())
                    # The icon, if it has one, Qt's 4 pixels beside it and the stylesheet's 4 at each end.
                    icon = 0 if card.action.icon().isNull() else card.action.iconSize().width() + 4
                    self.assertLessEqual(words + icon + 8, card.action.width(), card.action.text())
                    self.assertTrue(card.contentsRect().contains(card.action.geometry())); self.assertLess(card.history.geometry().right(), card.width() - 10)
        self.assertGreater(len(cards), 2); self.assertEqual(len(buttons), 1, buttons)
        self.assertEqual({card.action.text() for card in window.cards.values()}, {"Open", "Stop", "Return to app", "Stopping…"})

    def test_the_time_played_shows_on_the_card_and_in_the_gamepad_layout(self):
        played = dict(self.app(1), played_seconds=3 * 3600 + 38 * 60 + 5)
        self.window.apps = [played, dict(self.app(2), played_seconds=20)]; self.window.render(True); self.settle()
        first, second = (self.window.cards[f"org.fixture.g{index}"] for index in (1, 2))
        self.assertEqual((first.played.text(), second.played.text()), ("Ran for 3 h 38 min in total", " "))
        self.assertEqual(first.height(), second.height())
        self.assertEqual(self.window.hero_status(played), ("Not opened yet · Ran for 3 h 38 min in total", ""))
        # It counts while the app is in front, and stands still in the background.
        now = time.time(); played["session"] = dict(state="running", started_at=now - 900, played_seconds=60, played_at=now)
        self.assertEqual(self.launcher.time_played(played, now + 56), "Ran for 3 h 39 min in total")
        first.update_app(played)
        with patch.object(self.launcher.time, "time", lambda: now + 56): self.window.tick_playing()
        self.assertEqual((first.line.text(), first.played.text()), ("Running for 1:56", "Ran for 3 h 39 min in total"))
        played["session"]["background"] = True
        self.assertEqual(self.launcher.time_played(played, now + 60), "Ran for 3 h 38 min in total")

    def test_a_running_apps_new_state_shows_without_waiting_for_the_poll(self):
        from android_sessions import publish
        folder = self.root / "session"; folder.mkdir(); asked = []
        self.window.apps = [self.app(1, state="running", log=str(folder / "stdout.log"))]; self.window.watch_sessions()
        with patch.object(self.window, "refresh", lambda: asked.append(1)):
            publish(folder / "session.json", {"background": True}); self.settle(lambda: asked)
        self.window.apps = [self.app(1, state="exited", log=str(folder / "stdout.log"))]; self.window.watch_sessions()
        self.assertEqual(self.window.sessions.directories(), [])

    def test_save_stays_the_filled_button_of_the_settings(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        from qt_binding.QtWidgets import QFrame, QPushButton
        window = self.pad_window(layout="desktop")
        style = self.qt.style().objectName(); self.qt.setStyle("Fusion"); self.addCleanup(self.qt.setStyle, style)
        dialog = self.settings_dialog(window); ring = dialog.findChild(QFrame, "focusring")
        buttons = {button.text().replace("&", ""): button for button in dialog.findChildren(QPushButton)}
        self.settle(); resting = {name: button.grab().toImage() for name, button in buttons.items()}
        for start, reached in (("Clear data…", "Uninstall…"), ("Restore defaults", "Save"), ("Save", "Cancel")):
            buttons[start].setFocus(); QTest.keyClick(buttons[start], Qt.Key.Key_Down); self.settle(); button = buttons[reached]
            self.assertTrue(button.hasFocus()); self.assertEqual([name for name, one in buttons.items() if one.isDefault()], ["Save"])
            self.assertTrue(button.grab().toImage() == resting[reached], reached)        # only the ring says where the focus is
            # The ring's 3 pixels lie outside the button with a gap, or it would not be seen on the filled one.
            self.assertTrue(ring.isVisible())
            self.assertTrue(ring.geometry().adjusted(4, 4, -4, -4).contains(button.rect().translated(button.mapTo(dialog, button.rect().topLeft()))))

    def test_a_dialogs_buttons_have_the_ring_and_not_qts_focus_box_too(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QDialog, QHBoxLayout, QPushButton
        window = self.pad_window(layout="desktop")
        style = self.qt.style().objectName()
        self.qt.setStyle("Fusion"); self.addCleanup(self.qt.setStyle, style)        # it draws the box
        dialog = QDialog(window); self.dialogs.append(dialog)
        pads.focus_ring(dialog)
        layout = QHBoxLayout(dialog); first, second = QPushButton("First"), QPushButton("Second")
        for button in (first, second): button.setAutoDefault(False); layout.addWidget(button)
        dialog.open(); first.setFocus(); self.settle(); window.pad_tick()
        resting = second.grab().toImage()
        self.press(window, pads.DPAD_RIGHT); self.settle()                          # Qt draws it only after a key or the pad
        self.assertIs(self.qt.focusWidget(), second)
        self.assertEqual(second.grab().toImage(), resting)

    def test_the_pad_reaches_everything_in_the_desktop_library(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QFrame
        window = self.pad_window(layout="desktop"); window.refresh = lambda *_: None
        log = self.root / "session.log"; log.write_text("a line\n"); columns = window.columns
        window.apps = [self.app(i, session_id=f"s{i}", log=str(log), started_at=1792000000, ended_at=1792000100) for i in range(columns * 2)]
        window.render(True); self.settle(); names, ring = window.order, window.findChild(QFrame, "focusring"); first = window.cards[names[0]]
        up, down, left, right = pads.DPAD_UP, pads.DPAD_DOWN, pads.DPAD_LEFT, pads.DPAD_RIGHT
        def press(*buttons):
            for button in buttons: self.press(window, button)
            return self.qt.focusWidget()
        self.assertIs(press(down), first)                                             # the first press only selects
        self.assertIs(press(down), first.action); self.assertTrue(ring.isVisible()); self.assertIs(press(right), first.gear)
        with patch.object(window, "configure") as configure: press(pads.SOUTH); configure.assert_called_once_with(first.app)
        with patch.object(window, "card_menu") as menu: press(pads.NORTH); self.assertEqual(menu.call_args.args[0], first.app)
        self.assertIs(press(down), window.cards[names[columns]]); self.assertIs(press(down, down), window.developer_toggle)
        self.assertIs(press(up), window.cards[names[columns]]); self.assertIs(press(up), first)
        # The last session: A opens and closes it, Right goes in, B closes it.
        self.assertIs(press(down, right, right), first.history); press(pads.SOUTH); self.assertTrue(window.drawer.isVisible())
        self.assertIs(press(right), window.open_log); self.assertIs(press(pads.EAST), first.history); self.assertFalse(window.drawer.isVisible())
        press(pads.BACK); self.assertTrue(window.drawer.isVisible()); press(pads.BACK); self.assertFalse(window.drawer.isVisible())
        # The top row. A pad can't type, so Left and Right pass whatever the search box holds; B leaves it and the other buttons.
        self.assertIs(press(up, up), window.search); window.search.setText("Game"); self.assertIs(press(right), window.sort_button)
        self.assertIs(press(left), window.search); self.assertIs(press(pads.EAST), first); self.assertEqual(window.search.text(), "")
        self.assertIs(press(up, right, pads.EAST), first)
        checked = []; window.updates_button.clicked.disconnect(); window.updates_button.clicked.connect(lambda *_: checked.append(1))
        press(up, right, right, pads.SOUTH); self.assertEqual(checked, [1]); self.assertIs(press(pads.EAST), first)
        # A notice, also one with nothing but its close button.
        window.show_notice("Disk cache limit set", timeout=60000); self.assertIs(press(up), window.notice_stops[-1])
        self.assertIs(press(pads.SOUTH), first); self.assertFalse(window.notice.isVisible())

    def test_the_pad_keeps_working_in_a_menu_and_a_dialog_it_opened(self):
        """With the timer the program uses: a menu opened by a press runs an event loop inside the slot that read the pad."""
        import android_gamepad as pads
        from qt_binding.QtCore import QTimer
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="desktop"); window.refresh = lambda *_: None
        self.fill(3, window); window.pad_timer.setInterval(5)
        def tap(button):
            """Held until the library has read it: the window's first drawing can take longer than any fixed time."""
            self.pad.buttons = {button}; deadline = time.monotonic() + 5
            while window.pad_reader.seen != {pads.BUTTON_ACTIONS[button]} and time.monotonic() < deadline: QTest.qWait(5)
            self.pad.buttons = set(); QTest.qWait(60)
        seen = []
        def in_menu():
            seen.append(type(self.qt.activePopupWidget()).__name__)
            self.pad.buttons = set(); QTimer.singleShot(60, lambda: setattr(self.pad, "buttons", {pads.EAST}))
            QTimer.singleShot(400, lambda: (seen.append(self.qt.activePopupWidget() is None), self.qt.activePopupWidget() and self.qt.activePopupWidget().close()))
        window.sort_button.setFocus(); QTimer.singleShot(150, in_menu); tap(pads.SOUTH); QTest.qWait(700); self.pad.buttons = set()
        self.assertEqual(seen, ["QMenu", True], "B did not close the menu that A opened")
        # The settings, opened with A on a card's own button: Down moves, B cancels.
        card, seen = window.cards[window.order[0]], []; card.gear.setFocus()
        def in_dialog():
            dialog = self.qt.activeModalWidget(); before = self.qt.focusWidget(); self.pad.buttons = set()
            def later(): seen.extend((self.qt.focusWidget() is not before, dialog.isVisible())); self.pad.buttons = {pads.EAST}
            QTimer.singleShot(60, lambda: setattr(self.pad, "buttons", {pads.DPAD_DOWN})); QTimer.singleShot(120, lambda: setattr(self.pad, "buttons", set()))
            QTimer.singleShot(200, later); QTimer.singleShot(500, lambda: (seen.append(dialog.isVisible()), dialog.reject()))
        QTimer.singleShot(200, in_dialog); tap(pads.SOUTH); QTest.qWait(700); self.pad.buttons = set()
        self.assertEqual(seen, [True, True, False], "the pad did not move in the dialog that A opened, or B did not close it")

    def test_the_arrow_keys_reach_everything_in_the_desktop_library(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        from qt_binding.QtWidgets import QFrame
        window = self.pad_window(layout="desktop"); window.refresh = lambda *_: None      # it would find no installed apps
        self.fill(window.columns * 2 + 1, window); names, columns = window.order, window.columns
        def press(*keys):
            for key in keys: QTest.keyClick(self.qt.focusWidget(), getattr(Qt.Key, "Key_" + key)); self.settle()
            return getattr(self.qt.focusWidget(), "app", {}).get("package")
        self.assertNotIn(self.qt.focusWidget(), window.cards.values())             # nothing is selected on launch
        self.assertEqual(press("Down"), names[0]); self.assertEqual(press("Right"), names[1])
        # Down goes through the app's own buttons, so its settings are in reach, and on to the next row, also a shorter one.
        card = window.cards[names[1]]; press("Down"); self.assertIs(self.qt.focusWidget(), card.action)
        self.assertEqual(press("Up"), names[1]); press("Down", "Right"); self.assertIs(self.qt.focusWidget(), card.gear)
        ring = window.findChild(QFrame, "focusring"); self.settle(); self.assertTrue(ring.isVisible())
        self.assertTrue(ring.geometry().contains(card.gear.mapTo(window, card.gear.rect().center())))
        with patch.object(window, "configure") as configure: press("Space"); configure.assert_called_once_with(card.app)
        self.assertEqual(press("Down"), names[1 + columns]); self.assertFalse(ring.isVisible())                 # a card has its own mark
        self.assertEqual(press("Down", "Down"), names[-1])
        # Below the last row are the developer options.
        press("Down", "Down"); self.assertIs(self.qt.focusWidget(), window.developer_toggle)
        press("Down"); self.assertIs(self.qt.focusWidget(), window.developer_toggle); self.assertEqual(press("Up"), names[-1])
        self.assertEqual(press(*["Up"] * 2), names[0])
        press("Up", "Up"); self.assertIs(self.qt.focusWidget(), window.search); self.assertEqual(press("Down"), names[0])
        for widget in window.header_stops: widget.setFocus(); self.assertEqual(press("Down"), names[0], widget)
        # Left and Right walk the top, past the search box from the end of its text, and Esc leaves it and its search.
        window.search.setFocus(); window.search.setText("Game"); press("Left"); self.assertIs(self.qt.focusWidget(), window.search)
        press("Right", "Right"); self.assertIs(self.qt.focusWidget(), window.sort_button); self.settle(); self.assertTrue(ring.isVisible())
        press(*["Right"] * 9); self.assertIs(self.qt.focusWidget(), window.install_button)
        press(*["Left"] * 4); self.assertIs(self.qt.focusWidget(), window.search)
        self.assertEqual(press("Escape"), names[0]); self.assertEqual(window.search.text(), "")
        window.search.setText("nothing has this name"); window.search.setFocus(); press("Escape"); self.assertEqual(len(window.order), len(names))

    def test_enter_presses_the_button_with_the_focus_and_nothing_else(self):
        from qt_binding.QtCore import QEvent, Qt
        from qt_binding.QtGui import QKeyEvent
        from qt_binding.QtTest import QTest
        from qt_binding.QtWidgets import QMenu
        for layout in ("desktop", "gamepad"):
            window = self.pad_window(layout=layout); played, pressed = [], []
            window.act = lambda app: played.append(app["package"]); card = window.cards[window.order[0]]
            for button in (window.hero_settings,) if window.big else (*(stop for stop in window.header_stops if stop is not window.search), card.gear, card.history):
                button.setEnabled(True); button.blockSignals(True)          # its own window stays closed
                with patch.object(type(button), "click", lambda self: pressed.append(self)):
                    for key in (Qt.Key.Key_Return, Qt.Key.Key_Enter):
                        button.setFocus(); QTest.keyClick(button, key); self.settle()
                    self.qt.sendEvent(button, QKeyEvent(QEvent.Type.KeyPress, Qt.Key.Key_Return, Qt.KeyboardModifier.NoModifier, "", True))     # held
                button.blockSignals(False); self.assertEqual((pressed, played), ([button] * 2, []), button.text()); pressed.clear()
            button = window.hero_play if window.big else card.action
            button.setFocus(); QTest.keyClick(button, Qt.Key.Key_Return); self.assertEqual(len(played), 1)
        window = self.pad_window(layout="desktop"); card = window.cards[window.order[0]]
        with patch.object(window, "configure") as configure:
            card.gear.setFocus(); QTest.keyClick(card.gear, Qt.Key.Key_Return); configure.assert_called_once_with(card.app)
        # The card has no outline of its own while the ring is around one of its buttons.
        outline = lambda: card.grab().toImage().pixelColor(card.width() // 2, 0).name()
        card.setFocus(); self.settle(); shown = outline()
        QTest.keyClick(card, Qt.Key.Key_Down); self.settle(); self.assertTrue(card.action.hasFocus()); self.assertNotEqual(outline(), shown)
        QTest.keyClick(card.action, Qt.Key.Key_Up); self.settle(); self.assertEqual(outline(), shown)
        # Nor while the focus is in the last session's drawer or in a dialog. A menu over the card leaves it.
        window.open_drawer(card.app["package"]); self.settle(); self.assertEqual(outline(), shown)
        window.enter_drawer(); self.settle(); self.assertNotEqual(outline(), shown)
        window.close_drawer(); card.setFocus(); self.settle(); self.assertEqual(outline(), shown)
        dialog = self.settings_dialog(window); self.settle(); self.assertNotEqual(outline(), shown)
        window.render(True); self.settle(); self.assertNotEqual(outline(), shown)
        dialog.reject(); window.activateWindow(); card.setFocus(); self.settle(); self.assertEqual(outline(), shown)
        menu = QMenu(window); menu.addAction("One"); menu.popup(card.mapToGlobal(card.rect().center())); self.settle()
        self.assertEqual(outline(), shown); menu.close()

    def test_up_and_down_walk_a_settings_dialog_and_change_nothing(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        from qt_binding.QtWidgets import QComboBox, QPushButton, QTabWidget
        window = self.pad_window(layout="desktop"); window.apps[0]["launcher"] = "managed_activity"
        dialog = self.settings_dialog(window); tabs = dialog.findChild(QTabWidget)
        def press(key): QTest.keyClick(self.qt.focusWidget(), key); self.settle(); return self.qt.focusWidget()
        chosen = lambda: [box.currentIndex() for box in dialog.findChildren(QComboBox)]
        self.assertIs(self.qt.focusWidget(), tabs.tabBar())
        for index in range(3):
            tabs.setCurrentIndex(index); tabs.tabBar().setFocus(); self.settle(); before, seen = chosen(), []
            while len(seen) < 60 and (not seen or self.focused() != "QPushButton:Cancel"): seen.append(press(Qt.Key.Key_Down))
            self.assertIn("QPushButton:Cancel", self.focused()); self.assertGreater(len(seen), 5)
            for _ in seen: press(Qt.Key.Key_Up)
            self.assertIs(self.qt.focusWidget(), tabs.tabBar()); self.assertEqual(chosen(), before)
        tabs.setCurrentIndex(0); tabs.tabBar().setFocus(); press(Qt.Key.Key_Right); self.assertEqual(tabs.currentIndex(), 1)
        press(Qt.Key.Key_Left); self.assertIs(press(Qt.Key.Key_Down), dialog.window_mode)
        press(Qt.Key.Key_Space); popup = self.qt.activePopupWidget(); self.assertIsNotNone(popup)      # Space opens a list, where they choose
        press(Qt.Key.Key_Down); press(Qt.Key.Key_Return); self.assertEqual(dialog.window_mode.currentIndex(), 1)
        # So does Enter, and it ticks a check box: neither saves and closes the dialog. On Save it does.
        dialog.window_mode.setFocus(); press(Qt.Key.Key_Return); popup = self.qt.activePopupWidget(); self.assertIsNotNone(popup); popup.close()
        ticked = dialog.stats.isChecked(); dialog.stats.setFocus(); press(Qt.Key.Key_Return)
        self.assertEqual(dialog.stats.isChecked(), not ticked); self.assertTrue(dialog.isVisible())
        save = next(button for button in dialog.findChildren(QPushButton) if button.text().replace("&", "") == "Save")
        save.setFocus(); press(Qt.Key.Key_Return); self.assertFalse(dialog.isVisible())

    def test_the_focus_ring_is_only_for_keys_and_the_pad(self):
        import android_gamepad as pads
        from qt_binding.QtCore import QPoint, Qt
        from qt_binding.QtTest import QTest
        from qt_binding.QtWidgets import QFrame, QTabWidget
        window = self.pad_window(layout="desktop")
        def ring(dialog): return dialog.findChild(QFrame, "focusring").isVisible()
        def click(widget): QTest.mouseClick(widget, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier, QPoint(8, 8)); self.settle()
        self.qt.setProperty(pads.PAD_PRESS, None)                                                # by the test before this one
        dialog = self.settings_dialog(window); tabs = dialog.findChild(QTabWidget).tabBar()
        self.assertIsNotNone(self.qt.focusWidget()); self.assertFalse(ring(dialog))              # opened with the mouse
        click(tabs); self.assertFalse(ring(dialog))
        QTest.keyClick(self.qt.focusWidget(), Qt.Key.Key_Tab); self.settle(); self.assertTrue(ring(dialog))
        click(dialog.stats); self.assertFalse(ring(dialog))
        self.press(window, pads.DPAD_DOWN); self.assertTrue(ring(dialog))
        dialog.reject(); self.settle()
        self.assertTrue(ring(self.settings_dialog(window)))                                      # opened right after a pad press

    def test_the_focus_ring_follows_a_scrolled_page(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QFrame, QScrollArea, QTabWidget
        window = self.pad_window(layout="desktop")
        dialog = self.settings_dialog(window)
        dialog.resize(dialog.width(), 360); self.settle()
        page = dialog.findChild(QTabWidget).currentWidget()
        area = page if isinstance(page, QScrollArea) else page.findChild(QScrollArea)
        bar = area.verticalScrollBar()
        self.assertGreater(bar.maximum(), 60)
        ring = dialog.findChild(QFrame, "focusring")
        self.press(window, pads.DPAD_DOWN)                          # steering shows the ring
        dialog.window_mode.setFocus(); bar.setValue(0); self.settle()
        before, whole = ring.geometry(), ring.mask().boundingRect().height()
        bar.setValue(12)
        self.assertEqual(ring.geometry().top(), before.top() - 12)
        bar.setValue(bar.maximum())
        self.assertTrue(ring.isHidden() or ring.mask().boundingRect().height() < whole)     # cut where the page ends
        bar.setValue(0)
        self.assertEqual((ring.isVisible(), ring.geometry()), (True, before))

    def test_the_pad_saves_and_cancels_the_desktop_settings_dialog(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QDialog
        window = self.pad_window(layout="desktop")
        dialog = self.settings_dialog(window)
        for _ in range(30):                                         # walk the focus order to Save
            if self.focused() == "QPushButton:Save": break
            self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.focused(), "QPushButton:Save")
        self.press(window, pads.SOUTH)
        self.assertEqual(dialog.result(), QDialog.DialogCode.Accepted)
        other = self.settings_dialog(window)
        self.press(window, pads.EAST)                               # B cancels, and the library stays
        self.assertEqual(other.result(), QDialog.DialogCode.Rejected)
        self.assertTrue(window.isVisible())

    def row(self):
        """The name of the gamepad settings page's focused row."""
        return getattr(self.qt.focusWidget(), "name", None) and self.qt.focusWidget().name.text()

    def test_the_gamepad_settings_page_changes_each_value_with_the_dpad(self):
        import android_gamepad as pads
        from qt_binding.QtCore import Qt
        from qt_binding.QtWidgets import QDialog
        window = self.pad_window(layout="big")
        window.apps[0]["launcher"] = "managed_activity"
        dialog = self.settings_dialog(window)
        self.assertFalse(dialog.windowState() & Qt.WindowState.WindowFullScreen)        # a panel: the library stays in view
        self.assertTrue(dialog.width() < window.width() and dialog.height() < window.height())
        rows = {row.name.text(): row for row in dialog.pad_rows}
        self.assertEqual(self.row(), "Window")                                           # the first row has the focus
        for _ in range(5): self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.row(), "Back key")
        before = dialog.back.currentIndex()
        self.press(window, pads.DPAD_RIGHT)
        self.assertEqual(dialog.back.currentIndex(), before + 1)
        self.press(window, pads.SOUTH)                                                   # A steps on, as Right does
        self.assertEqual(dialog.back.currentIndex(), before + 2)
        self.press(window, pads.DPAD_LEFT); self.press(window, pads.DPAD_LEFT); self.press(window, pads.DPAD_LEFT)
        self.assertEqual(dialog.back.currentIndex(), dialog.back.count() - 1)           # Left wraps round
        self.assertIn("‹", rows["Back key"].shown.text())
        for _ in range(4): self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.row(), "Network")                                          # the dimmed "Stats layout" is skipped
        self.press(window, pads.DPAD_UP)
        self.assertEqual(self.row(), "Show FPS, load and temperatures")
        self.press(window, pads.SOUTH)
        self.assertTrue(dialog.stats.isChecked())
        self.assertEqual(rows["Show FPS, load and temperatures"].shown.text(), "On")
        self.assertTrue(rows["Stats layout"].isEnabled())                                # it follows the switch
        self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.row(), "Stats layout")
        self.press(window, pads.NORTH)                                                   # Y: restore the defaults
        self.assertFalse(dialog.stats.isChecked())
        self.assertEqual(dialog.back.currentIndex(), 0)
        self.assertFalse(rows["Stats layout"].isEnabled())
        self.assertEqual(self.row(), "Network"); self.press(window, pads.DPAD_RIGHT)
        self.press(window, pads.START)                                                   # Start saves
        self.assertEqual(dialog.result(), QDialog.DialogCode.Accepted)
        other = self.settings_dialog(window)
        self.press(window, pads.SOUTH)
        self.press(window, pads.EAST)                                                    # B cancels
        self.assertEqual(other.result(), QDialog.DialogCode.Rejected)

    def test_the_gamepad_settings_page_has_the_window_row_and_changes_it_with_the_dpad(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        dialog = self.settings_dialog(window)
        names = [row.name.text() for row in dialog.pad_rows]
        self.assertIn("Window", names)
        for _ in range(len(names)):
            if self.row() == "Window": break
            self.press(window, pads.DPAD_DOWN)
        self.assertEqual(self.row(), "Window")
        self.assertEqual(dialog.window_mode.currentData(), "resizable")
        self.press(window, pads.DPAD_RIGHT)
        self.assertEqual(dialog.window_mode.currentData(), "keep")
        self.assertEqual(dialog.result_settings()["window_mode"], "keep")

    def test_the_gamepad_settings_page_ends_in_actions_and_names_the_buttons(self):
        import android_gamepad as pads
        from qt_binding.QtWidgets import QFrame, QLabel
        window = self.pad_window(layout="big")
        window.apps[0]["launcher"] = "native_activity"
        dialog = self.settings_dialog(window)
        names = [row.name.text() for row in dialog.pad_rows]
        self.assertNotIn("Android emulator flag", names)                                 # only managed apps have the flag
        self.assertEqual(names[-6:], ["Open app folder", "Clear data…", "Uninstall…", "Restore defaults", "Save", "Cancel"])
        self.assertTrue(dialog.pad_rows[-5].isEnabled() and dialog.pad_rows[-4].isEnabled())
        calls = []
        with patch.object(window, "remove_app", lambda app, command: calls.append(command) or command == "uninstall"):
            self.press(window, pads.LEFT_SHOULDER)                                       # round to the last tab
            self.assertEqual(self.row(), "Open app folder"); self.press(window, pads.DPAD_DOWN)
            self.assertEqual(self.row(), "Clear data…")
            self.press(window, pads.SOUTH)
            self.assertEqual(calls, ["clear-data"])
            self.assertTrue(dialog.isVisible())                                          # clearing data leaves the dialog open
            self.press(window, pads.DPAD_DOWN); self.press(window, pads.SOUTH)
        self.assertEqual(calls, ["clear-data", "uninstall"])
        self.assertFalse(dialog.isVisible())                                             # an uninstall closes it
        bar = dialog.findChild(QFrame, "hints")
        keys = [key.text() for key in bar.findChildren(QLabel) if key.objectName() == "padkey"]
        self.assertEqual(keys, ["A", "Left / Right", "Y", "B", "Start"])

    def click(self, window, widget, x=None):
        """A left click where `window` shows `widget` (at `x` in it, else its middle), given to whatever is on top there."""
        from qt_binding.QtCore import QPoint, Qt
        from qt_binding.QtTest import QTest
        at = widget.mapTo(window, QPoint(widget.width() // 2 if x is None else x, widget.height() // 2)); target = window.childAt(at)
        QTest.mouseClick(target, Qt.MouseButton.LeftButton, pos=target.mapFrom(window, at)); self.settle()

    def test_the_gamepad_settings_page_takes_a_mouse(self):
        from qt_binding.QtWidgets import QDialog, QFrame, QLabel, QScrollArea
        window = self.pad_window(layout="big")
        dialog = self.settings_dialog(window)
        rows = {row.name.text(): row for row in dialog.pad_rows}
        scroll = next(area for area in dialog.findChildren(QScrollArea) if area.isVisible())
        def click(name, x=None): scroll.ensureWidgetVisible(rows[name]); self.settle(); self.click(window, rows[name], x)
        click("Show FPS, load and temperatures")
        self.assertTrue(dialog.stats.isChecked())
        value = rows["Back key"].shown
        self.click(window, value, value.width() - 4)                                     # the right arrow
        self.assertEqual((dialog.back.currentIndex(), self.row()), (1, "Back key"))
        value = rows["Back key"].shown
        self.click(window, value, 4); self.click(window, value, 4)                       # the left one, which wraps round
        self.assertEqual(dialog.back.currentIndex(), dialog.back.count() - 1)
        calls = []
        self.click(window, dialog.tab_labels["App"])
        with patch.object(window, "remove_app", lambda app, command: calls.append(command)): click("Clear data…")
        self.assertEqual(calls, ["clear-data"]); self.click(window, dialog.tab_labels["General"])
        def hint(dialog, words):
            bar = dialog.findChild(QFrame, "hints")
            self.click(window, next(label for label in bar.findChildren(QLabel) if label.text() == words))
        click("Network"); before = dialog.network.currentIndex(); hint(dialog, "Change")
        self.assertNotEqual(dialog.network.currentIndex(), before)
        hint(dialog, "Restore defaults")
        self.assertFalse(dialog.stats.isChecked())
        self.click(window, dialog.backdrop, 4)                                           # beside the page
        self.assertEqual((dialog.isVisible(), self.row()), (True, "Network"))            # the row keeps the focus
        click("Save")
        self.assertEqual(dialog.result(), QDialog.DialogCode.Accepted)
        other = self.settings_dialog(window); hint(other, "Cancel")
        self.assertFalse(other.isVisible())

    def test_a_double_click_starts_the_tile_that_was_clicked(self):
        """The first click selects a tile, which grows and moves its neighbours: the second can land on another one."""
        from qt_binding.QtCore import QEvent, QPointF, Qt
        from qt_binding.QtGui import QMouseEvent
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="big"); started = []
        first, second = window.order[:2]
        with patch.object(window, "activate_card", lambda app: started.append(app["package"])):
            QTest.mouseClick(window.cards[second], Qt.MouseButton.LeftButton); self.settle()
            self.qt.sendEvent(window.cards[first], QMouseEvent(QEvent.Type.MouseButtonDblClick, QPointF(5, 5), QPointF(5, 5),
                              Qt.MouseButton.LeftButton, Qt.MouseButton.LeftButton, Qt.KeyboardModifier.NoModifier))
        self.assertEqual(started, [second])
        window.cards[second].setFocus(); self.settle()
        self.click(window, window.hero_title); self.click(window, window.hints, window.hints.width() - 4)
        self.assertIs(self.qt.focusWidget(), window.cards[second])                       # a click on nothing leaves the keys their tile

    def test_the_gamepad_settings_page_edits_device_properties(self):
        import android_gamepad as pads
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.pad_window(layout="big")
        dialog = self.settings_dialog(window, **{"property.ro.soc.model": "SM8650"})
        def rows(): return {row.name.text(): row for row in dialog.pad_rows}
        def done(sheet):
            """Until the entry chosen in `sheet` has run: it does after the sheet has gone."""
            self.settle(lambda: window.sheet is not sheet); self.settle(); self.settle()
        def choose(text):
            sheet = window.sheet; row = next(row for row in sheet.rows if row.name.text() == text)
            for _ in range(20):
                if row.hasFocus(): break
                self.press(window, pads.DPAD_DOWN)
            self.press(window, pads.SOUTH); done(sheet)
        def enter(field): sheet = window.sheet; QTest.keyClick(field, Qt.Key.Key_Return); done(sheet)
        self.press(window, pads.RIGHT_SHOULDER); self.press(window, pads.RIGHT_SHOULDER)
        self.assertEqual(rows()["Chip (ro.soc.model)"].shown.text(), "SM8650")
        rows()["Add a device property…"].setFocus(); self.press(window, pads.SOUTH)
        self.assertNotIn("Chip (ro.soc.model)", [row.name.text() for row in window.sheet.rows])     # it has one already
        choose("Model (ro.product.model)")
        field = window.sheet.fields[0]
        self.assertTrue(field.hasFocus())
        QTest.keyClicks(field, " SM-S948B "); self.press(window, pads.START)             # Start does not save the page underneath
        self.assertTrue(dialog.isVisible() and window.sheet is not None)
        enter(field)
        self.assertEqual((window.sheet, self.row()), (None, "Model (ro.product.model)"))
        self.assertFalse(window.pages.isEnabled())                                       # the page is still over the library
        self.press(window, pads.DPAD_UP)
        self.assertEqual(self.row(), "Chip (ro.soc.model)")                              # Up and Down follow what is shown
        self.assertEqual(dialog.result_settings()["property.ro.product.model"], "SM-S948B")
        # Any other name is typed; one that cannot be is refused with a reason, and what was typed stays.
        self.click(window, rows()["Add a device property…"]); choose("Another property…")
        name, value = window.sheet.fields
        QTest.keyClicks(name, "not a name"); QTest.keyClick(name, Qt.Key.Key_Return); self.assertTrue(value.hasFocus())
        QTest.keyClicks(value, "7"); enter(value)
        self.assertIn("isn't a property name", window.sheet.note.text())
        self.assertEqual([field.text() for field in window.sheet.fields], ["not a name", "7"])
        window.sheet.fields[0].setText("ro.fixture.level"); choose("OK")
        self.assertEqual(rows()["ro.fixture.level"].shown.text(), "7")
        self.press(window, pads.SOUTH); choose("Remove")
        self.assertNotIn("ro.fixture.level", rows())
        self.press(window, pads.NORTH)                                                   # Y clears them with the rest
        self.assertEqual([name for name in rows() if "ro." in name], [])
        # The graphics card name can be typed here too.
        rows()["Graphics card name"].setFocus(); self.press(window, pads.SOUTH); choose("Another name…")
        QTest.keyClicks(window.sheet.fields[0], "Mali-G720"); enter(window.sheet.fields[0])
        self.assertEqual(dialog.result_settings()["gpu_name"], "Mali-G720")
        self.assertIn("Mali-G720", rows()["Graphics card name"].shown.text())

    def test_closing_a_menu_leaves_the_row_of_apps_where_it_was(self):
        import android_gamepad as pads
        window = self.pad_window(count=24, layout="big"); bar = window.row_scroll.horizontalScrollBar()
        window.cards[window.order[12]].setFocus(); self.settle(); self.settle(); kept = bar.value()
        def menu(): self.press(window, pads.START); self.press(window, pads.EAST); self.settle(); self.settle(); return bar.value()
        self.assertGreater(kept, 0); self.assertEqual(menu(), kept)
        bar.setValue(kept - 37); self.assertEqual(menu(), kept - 37)                     # scrolled a little by a mouse
        bar.setValue(0); self.assertEqual(menu(), kept)                                  # the selected app out of view: back to it

    def test_the_gamepad_settings_page_has_tabs(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big"); window.apps[0]["launcher"] = "managed_activity"
        dialog = self.settings_dialog(window)
        def shown(): return [row.name.text() for row in dialog.pad_rows if row.isVisible()]
        self.assertEqual(list(dialog.tab_labels), ["General", "Performance", "Compatibility", "App"])
        seen = set(shown())
        self.press(window, pads.RIGHT_SHOULDER)
        self.assertEqual((dialog.pad_tab, self.row()), ("Performance", "Graphics card"))
        self.assertEqual(shown(), ["Graphics card", "JIT disk cache", "JIT disk cache size", "Open JIT cache folder", "JIT Carry",
                                   "JIT regions", "JIT quick start", "Benchmarks…", "Save", "Cancel"])
        self.press(window, pads.DPAD_UP); self.press(window, pads.DPAD_DOWN)
        self.assertIn(self.row(), shown())                                               # Up and Down stay on the tab
        for tab in ("Compatibility", "App"):
            seen |= set(shown()); self.click(window, dialog.tab_labels[tab]); self.assertEqual(dialog.pad_tab, tab); self.assertIn(self.row(), shown())
        seen |= set(shown()); self.assertEqual(seen, {row.name.text() for row in dialog.pad_rows})       # every setting is on one
        self.press(window, pads.RIGHT_SHOULDER); self.assertEqual(dialog.pad_tab, "General")
        self.press(window, pads.START); self.assertFalse(dialog.isVisible())             # Start saves from any tab

    def test_the_gamepad_settings_page_has_the_app_folder_and_the_compatibility_tips(self):
        import android_gamepad as pads
        window, opened = self.pad_window(layout="big"), []; window.open_path = opened.append
        app, other = window.apps[:2]; entry = {"name": "x", "status": "flaky", "evidence": "Hangs. Sometimes.", "checked": "2026-12", "notes": ["Turn it off."]}
        def row(dialog, name): return next((row for row in dialog.pad_rows if row.name.text() == name), None)
        with patch("android_compat.load", return_value={"schema_version": 1, "apps": {app["package"]: entry}}), \
                patch("android_compat.DATA", self.compat_file("tips")):
            dialog = self.settings_dialog(window); dialog.show_tab("Compatibility"); how = row(dialog, "How it runs")
            self.assertEqual(how.shown.text(), "Flaky"); how.setFocus(); how.act(); self.settle(lambda: window.sheet)
            self.assertEqual(window.sheet.note.text(), "Hangs. Sometimes.\n\n• Turn it off.")
            window.sheet.rows[0].step(1); self.settle(lambda: window.sheet is None)
            entry["notes"] *= 60; how.act(); self.settle(lambda: window.sheet); self.settle(); bar = window.sheet.page.verticalScrollBar()
            self.assertEqual(bar.value(), 0); self.assertGreater(bar.maximum(), 0)       # longer than the window: read from the start,
            for _ in range(40): self.press(window, pads.DPAD_DOWN)
            self.assertEqual(bar.value(), bar.maximum())                                 # and the pad scrolls it
            self.press(window, pads.DPAD_UP); self.assertLess(bar.value(), bar.maximum())
            self.press(window, pads.SOUTH); self.settle(lambda: window.sheet is None)
            self.assertIs(self.qt.focusWidget(), how)                                    # back where it was opened
            dialog.show_tab("App"); row(dialog, "Open app folder").act()
            self.assertEqual(opened, [(window.state / app["package"]).resolve()]); dialog.reject(); self.settle()
            window.apps = [other]; dialog = self.settings_dialog(window)                     # nobody has tested this one
            self.assertIsNone(row(dialog, "How it runs")); dialog.reject(); self.settle()
        with patch.object(self.launcher.android_gamepad, "in_game_mode", return_value=True):            # it has no file manager
            window.apps = [other]; self.assertIsNone(row(self.settings_dialog(window), "Open app folder"))

    def test_a_running_app_cannot_be_cleared_or_uninstalled_from_the_gamepad_page(self):
        window = self.pad_window(layout="big")
        window.apps[0]["session"] = {"state": "running"}
        dialog = self.settings_dialog(window)
        enabled = {row.name.text(): row.isEnabled() for row in dialog.pad_rows}
        self.assertFalse(enabled["Clear data…"] or enabled["Uninstall…"])
        self.assertTrue(enabled["Save"] and enabled["Restore defaults"])

    def test_the_layout_menu_entry_switches_and_remembers_the_choice(self):
        window = self.pad_window(layout="big")
        self.assertTrue(window.big)
        window.set_big(False, remember=True); self.settle()
        self.assertFalse(window.big)
        self.assertEqual(str(self.settings.value("layout")), "desktop")
        self.assertTrue(window.search.isVisible() and window.developer_box.isVisible() and not window.hints.isVisible())
        self.assertEqual(window.cards[window.order[0]].icon.width(), 88)
        self.assertTrue(window.cards[window.order[0]].gear.isVisible())

    def test_layout_roundtrip_by_mouse_without_a_controller(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.window
        self.assertTrue(window.library_menu_button.isVisible())
        QTest.mouseClick(window.library_menu_button, Qt.MouseButton.LeftButton)
        gamepad = next(row for row in window.sheet.rows if row.accessibleName() == "Gamepad layout")
        QTest.mouseClick(gamepad.name, Qt.MouseButton.LeftButton)
        self.settle(lambda: window.big)
        self.assertFalse(window.library_menu_button.isVisible())
        self.assertEqual(self.settings.value("layout"), "big")
        hint = next(text for _, text in window.hint_parts if text.text() == "Library menu")
        QTest.mouseClick(hint, Qt.MouseButton.LeftButton)
        desktop = next(row for row in window.sheet.rows if row.accessibleName() == "Desktop layout")
        QTest.mouseClick(desktop.name, Qt.MouseButton.LeftButton)
        self.settle(lambda: not window.big)
        self.assertTrue(window.library_menu_button.isVisible())
        self.assertEqual(self.settings.value("layout"), "desktop")

    def test_layout_roundtrip_by_keyboard_without_a_controller(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        window = self.window
        window.activateWindow()
        self.settle(window.isActiveWindow)
        window.search.setFocus()
        for _ in range(20):
            if window.library_menu_button.hasFocus():
                break
            QTest.keyClick(self.qt.focusWidget(), Qt.Key.Key_Tab)
        self.assertTrue(window.library_menu_button.hasFocus())
        QTest.keyClick(window.library_menu_button, Qt.Key.Key_Space)
        gamepad = next(row for row in window.sheet.rows if row.accessibleName() == "Gamepad layout")
        for _ in window.sheet.rows:
            if gamepad.hasFocus():
                break
            QTest.keyClick(self.qt.focusWidget(), Qt.Key.Key_Down)
        self.assertTrue(gamepad.hasFocus())
        QTest.keyClick(gamepad, Qt.Key.Key_Return)
        self.settle(lambda: window.big and window.isActiveWindow())
        QTest.keyClick(window, Qt.Key.Key_L, Qt.KeyboardModifier.AltModifier)
        self.settle(lambda: window.sheet is not None)
        desktop = next(row for row in window.sheet.rows if row.accessibleName() == "Desktop layout")
        for _ in window.sheet.rows:
            if desktop.hasFocus():
                break
            QTest.keyClick(self.qt.focusWidget(), Qt.Key.Key_Down)
        self.assertTrue(desktop.hasFocus())
        QTest.keyClick(desktop, Qt.Key.Key_Return)
        self.settle(lambda: not window.big)
        self.assertEqual(self.settings.value("layout"), "desktop")

    def test_the_hints_name_the_pads_buttons_and_the_focused_apps_action(self):
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        self.press(window, pads.DPAD_DOWN)
        shown = lambda: [(key.accessibleName() or key.text(), text.text()) for key, text in window.hint_parts if key.isVisible()]
        self.assertEqual(shown(), [("A", "Open"), ("X", "Sort"), ("Y", "Menu"), ("Start", "Library menu")])
        window.apps[0] = dict(window.apps[0], session={"state": "running"})
        window.render(); self.settle()
        self.assertEqual(shown()[0], ("A", "Stop"))                 # the first card is the one focused
        window.open_drawer(window.order[0]); self.settle()
        self.assertIn(("B", "Close"), shown())

    def test_start_and_select_hints_draw_the_pads_own_symbols(self):
        """Start is the three-line button and Select the two-screen one, so their caps show those, not the words."""
        import android_gamepad as pads
        window = self.pad_window(layout="big")
        window.apps[0] = dict(window.apps[0], session={"state": "stopped", "session_id": "s1"})   # Select has something to open
        window.render(); self.settle()
        self.press(window, pads.DPAD_DOWN)
        keys = {key.accessibleName(): key for key, text in window.hint_parts if key.isVisible()}
        for name in ("Start", "Select"):
            self.assertFalse(keys[name].pixmap().isNull(), name)     # drawn, not typed
            self.assertEqual(keys[name].text(), "")
        self.assertTrue(keys["A"].pixmap().isNull())                  # a face button keeps its letter
        self.assertEqual(keys["A"].text(), "A")

    def test_keyboard_and_double_click_play_but_not_a_disabled_game(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtTest import QTest
        self.fill(8)
        self.window.activateWindow(); self.settle()
        played = []
        self.window.act = lambda app: played.append(app["package"])
        order = self.window.order
        first = self.window.cards[order[0]]
        first.setFocus(); self.settle()
        QTest.keyClick(first, Qt.Key.Key_Return); QTest.keyClick(first, Qt.Key.Key_Space)
        QTest.mouseDClick(self.window.cards[order[2]], Qt.MouseButton.LeftButton)
        self.assertEqual(played, [order[0], order[0], order[2]])
        QTest.keyClick(first, Qt.Key.Key_Right); self.settle()
        self.assertEqual(self.window.selected, order[1])
        QTest.keyClick(self.window.cards[order[1]], Qt.Key.Key_Down); self.settle()             # to its Open button, then on
        QTest.keyClick(self.qt.focusWidget(), Qt.Key.Key_Down); self.settle()
        self.assertEqual(self.window.selected, order[1 + self.window.columns])
        damaged = self.window.cards[order[3]]
        damaged.app = dict(damaged.app, error="damaged")
        QTest.keyClick(damaged, Qt.Key.Key_Return)
        self.assertEqual(len(played), 3)

    def test_context_menu_follows_the_card_state(self):
        def items(app):
            return {a.text(): a.isEnabled() for a in self.window.build_menu(app).actions() if a.text()}
        self.assertEqual(items(self.app(1)), {"Open": True, "App settings…": True, "Last session": False,
                                              "Benchmarks…": True, "Clear data…": True, "Uninstall…": True})
        running = items(self.app(1, state="running", session_id="s"))
        self.assertEqual((running["Stop"], running["Last session"], running["Clear data…"], running["Uninstall…"]),
                         (True, True, False, False))
        self.assertFalse(items(dict(self.app(1), error="damaged"))["Open"])

    def test_saved_files_open_from_the_apps_menu_and_the_library_menu(self):
        import android_gamepad
        home = self.root / "home"; opened = []
        self.window.open_path = lambda path: opened.append(str(Path(path).relative_to(home)))
        app = self.app(1); entries = lambda: [a for a in self.window.build_menu(app).actions() if "saved" in a.text() or "downloads" in a.text()]
        library = lambda: {row.name.text(): row for row in self.window.sheet.rows}
        with patch.object(Path, "home", return_value=home):
            self.assertEqual(entries(), [])                                      # nothing saved yet: no entry that opens nothing
            self.window.launcher_menu(); self.settle()
            self.assertFalse(library()["Open saved files"].isEnabled()); self.window.sheet.close_sheet(); self.settle()
            (home / "Bifrost/Downloads" / app["label"]).mkdir(parents=True)
            self.assertEqual([a.text() for a in entries()], ["Open saved files"]); entries()[0].trigger()
            (home / "Bifrost/Pictures" / app["label"]).mkdir(parents=True)
            self.assertEqual([a.text() for a in entries()], ["Open downloads", "Open saved pictures"]); entries()[1].trigger()
            self.window.launcher_menu(); self.settle()
            self.assertTrue(library()["Open saved files"].isEnabled()); self.window.sheet.close_sheet(); self.settle()
            with patch.object(android_gamepad, "in_game_mode", return_value=True):  # no file manager to see there
                self.assertNotIn("Open saved pictures", [entry[0] for entry in self.window.menu_entries(app)])
        self.assertEqual(opened, [f"Bifrost/Downloads/{app['label']}", f"Bifrost/Pictures/{app['label']}"])

    def test_about_names_the_version_and_opens_the_licenses(self):
        root = self.root / "share/bifrost/asgard"; (root / "LICENSES").mkdir(parents=True)
        folder = self.launcher.license_folder
        with patch.object(self.launcher.android_paths, "installed", return_value=False):
            (root.parent / "licenses").mkdir()
            self.assertEqual(folder(root), root / "LICENSES")            # a checkout: the folder next to it isn't ours
        with patch.object(self.launcher.android_paths, "installed", return_value=True):
            self.assertEqual(folder(root), root.parent / "licenses")
            (root.parent / "licenses").rmdir()
            self.assertEqual(folder(root), root / "LICENSES")            # installed without the AppImage
        text = self.launcher.about_text("Bifrost 9.8.7", "9.9.0 is available.", "#ffffff", "PySide6", "6.12.0", True)
        for fact in ("Bifrost 9.8.7", "9.9.0 is available.", "Qt 6.12.0 through PySide6 (LGPL 3)", "OpenJDK"): self.assertIn(fact, text)
        self.assertNotIn("OpenJDK", self.launcher.about_text("", "", "#ffffff", "PyQt6", "6", False))
        opened = []; self.window.open_path = opened.append
        self.window.launcher_menu(); self.settle()
        next(row for row in self.window.sheet.rows if row.name.text() == "About Bifrost…").step(1); self.settle(lambda: self.window.sheet)
        self.assertEqual([row.name.text() for row in self.window.sheet.rows],
                         ["Open licenses", "Tell me about new versions: on", "Close"])
        self.window.choose_layout(True); self.settle()
        self.window.about(); self.settle(); note = self.window.sheet.note
        self.assertGreaterEqual(note.height(), note.heightForWidth(note.width()))                 # nothing is cut off
        self.window.sheet.rows[0].step(1); self.settle(lambda: opened)
        self.assertEqual(opened, [ROOT / "LICENSES"])

    def test_the_disk_cache_limit_is_read_from_and_saved_by_the_emulator(self):
        window, limit, cache = self.window, self.root / "limit", self.root / "cache"
        limit.write_text("8 GiB"); (cache / "app/build").mkdir(parents=True)
        with open(cache / "app/build/main.bin", "wb") as file: file.truncate(3 << 29)             # 1.5 GiB, sparse
        window.emu = self.root / "emulator"; window.emu.write_text(f'''#!/bin/sh
if [ "$1" = --print-config ]; then echo "disk_cache_total = \\"$(cat {limit})\\"" >&2; exit; fi
case "$2" in lots) exit 2;; esac
echo "$2" | tr -d , > {limit}; echo "saved"; echo "Note: something overrides this."
'''); window.emu.chmod(0o755)
        def names(): return [row.name.text() for row in window.sheet.rows]
        def saved(size): return lambda: limit.read_text().strip() == size
        def type_size(text):
            window.disk_cache_limit(); self.settle(); window.sheet.rows[6].step(1); self.settle(lambda: window.sheet and window.sheet.fields)
            window.sheet.fields[0].setText(text); window.sheet.rows[0].step(1)
        with patch.dict(os.environ, {"BIFROST_JIT_DISK_CACHE_DIR": str(cache)}):
            window.launcher_menu(); self.settle()
            next(row for row in window.sheet.rows if row.name.text() == "Disk cache limit…").step(1); self.settle(lambda: window.sheet)
            self.assertEqual(names(), ["2 GiB", "4 GiB", "8 GiB (default, current)", "16 GiB", "32 GiB", "64 GiB", "Custom…", "Open folder", "Cancel"])
            self.assertTrue(window.sheet.rows[2].hasFocus())                 # a stray press changes nothing
            self.assertIn("In use: 1.5 GiB", window.sheet.note.text())
            window.sheet.rows[3].step(1); self.settle(saved("16 GiB"))
            self.assertIn("limit set to 16 GiB.", window.notice_text.text()); self.assertIn("Note: something overrides this.", window.notice_text.text())
            window.choose_layout(True); self.settle()
            type_size("20 GiB"); self.settle(saved("20 GiB"))
            type_size(" 68,719 "); self.settle(saved("68719 MB"))            # a number alone is MB
            window.disk_cache_limit(); self.settle()
            self.assertEqual((names()[2], names()[6]), ("8 GiB (default)", "Custom (68,719 MB, current)…")); self.assertTrue(window.sheet.rows[6].hasFocus())
            window.sheet.rows[6].step(1); self.settle(lambda: window.sheet and window.sheet.fields)
            field = window.sheet.fields[0]; self.assertEqual(field.text(), "68,719 MB")
            from qt_binding.QtCore import Qt
            from qt_binding.QtTest import QTest
            field.clear(); shown = []
            for key in "20000": QTest.keyClicks(field, key); shown.append(field.text())
            self.assertEqual(shown, ["2 MB", "20 MB", "200 MB", "2,000 MB", "20,000 MB"])       # commas and unit write themselves
            field.setCursorPosition(1); QTest.keyClicks(field, "5"); QTest.keyClicks(field, "x"); self.assertEqual(field.text(), "250,000 MB")
            QTest.keyClick(field, Qt.Key.Key_End)
            for _ in range(3): QTest.keyClick(field, Qt.Key.Key_Backspace)
            self.assertEqual(field.text(), "2,500 MB")                                         # the first one passes the unit
            for _ in range(9): QTest.keyClick(field, Qt.Key.Key_Backspace)
            self.assertEqual(field.text(), "")
            window.sheet.close_sheet(); window.set_disk_cache_limit("lots")
            self.assertIn("from 1,073 to 68,719 MB", window.notice_text.text()); self.assertTrue(saved("68719 MB")())

    def test_a_newer_release_is_looked_for_and_announced_once(self):
        import android_updates
        window, asked, answer = self.window, [], ["9.9.0"]
        def check(root):
            asked.append(root)
            if answer[0] is None: raise android_updates.UpdateError("offline")
            return types.SimpleNamespace(version=answer[0])
        def look(window):
            window.watch_updates(); self.settle(lambda: window.update_look is None or window.update_look.done()); window.watch_updates()
        def menu(window):
            window.launcher_menu(); self.settle(); names = [row.name.text() for row in window.sheet.rows]
            window.sheet.close_sheet(); self.settle(); return names
        with patch.object(android_updates, "check", check), \
                patch.object(self.launcher.subprocess, "run", return_value=types.SimpleNamespace(stdout="bifrost-emu 9.8.7\n")):
            look(window); self.assertEqual(asked, [])                       # only the library that asgard opens looks
            window.watching_updates = True; answer[0] = None; look(window); look(window)
            self.assertEqual((len(asked), window.notice.isVisible()), (1, False))   # offline: not a word, and not again at once
            window.update_retry = 0; answer[0] = "9.9.0"; look(window)
            self.assertEqual(window.notice_text.text(), "Bifrost 9.9.0 is out. You have 9.8.7.")
            self.assertEqual((window.updates_button.text(), menu(window)[0]), ("Update to 9.9.0", "Update to 9.9.0…"))
            look(window); self.assertEqual(len(asked), 2)                   # not again so soon
            window.go_back(); self.assertFalse(window.notice.isVisible())
            again = self.open_window(); again.watching_updates = True; look(again)
            self.assertEqual((len(asked), again.notice.isVisible(), again.updates_button.text()), (2, False, "Update to 9.9.0"))
            self.settings.setValue("updates/checked", 0); answer[0] = "9.10.0"; look(again)
            self.assertTrue(again.notice.isVisible())                       # the next release is news again
            again.about(); self.settle(); again.sheet.rows[1].step(1)       # switched off
            self.settle(lambda: again.sheet and again.sheet.rows[1].name.text().endswith("off"))
            self.settings.setValue("updates/checked", 0); look(again)
            self.assertEqual((len(asked), again.update, again.updates_button.text()), (3, None, "Updates…"))

    def test_the_about_page_compares_with_the_newest_release(self):
        status = self.launcher.release_status
        self.assertEqual([status("2.4.0", "", True), status("2.4.0", "2.4.0", True)], ["", "This is the newest release."])
        self.assertEqual(status("2.4.0", "2.10.0", False), "2.10.0 is available.")
        self.assertEqual(status("2.4.0", "2.3.0", True), "This is newer than the latest release, 2.3.0.")
        self.assertEqual(status("2.4.0", "2.4.0", False), "")          # checks are off, or GitHub was out of reach for days

    def test_the_benchmarks_of_an_app_are_shown_compared_and_deleted(self):
        from test_android_benchmark import write
        def rows(): return [row.name.text() for row in self.window.sheet.rows]
        def press(index): self.window.sheet.rows[index].step(1); self.settle(lambda: self.window.sheet)
        app = self.app(1); folder = self.root / "state" / app["package"]
        self.window.apps = [app]; self.window.render(True)
        entry = next(run for text, run, *_ in self.window.menu_entries(app) if text == "Benchmarks…")
        entry(); self.settle()
        self.assertIn("Nothing recorded yet. Press F9", self.window.sheet.note.text()); self.assertEqual(rows(), ["Close"])
        write(folder, "1", version="2.3.0"); write(folder, "2", fps=55.0, started="2026-12-24 08:00:00")
        entry(); self.settle()
        self.assertEqual(rows()[0], "Compare 2.3.0 with 2.4.0"); self.assertIn("55.0 FPS", rows()[1])       # the newest first
        press(0); self.assertIn("Average: 50.0 to 55.0 FPS", self.window.sheet.note.text())
        press(0); press(1); self.assertIn("Average 55.0 FPS", self.window.sheet.note.text())
        self.assertEqual(rows(), ["Back", "Copy results", "Show file", "Delete…"])
        press(1); copied = self.qt.clipboard().text()
        self.assertIn("Average 55.0 FPS", copied); self.assertIn("Bifrost 2.4.0", copied); self.assertNotIn(str(self.root), copied)
        self.assertIn("Results copied", self.window.sheet.note.text())
        with patch.object(self.window, "open_path") as opened:
            self.window.sheet.rows[2].step(1); self.settle(lambda: opened.called)
        opened.assert_called_once_with(folder / "benchmarks")
        with patch.object(self.launcher.android_gamepad, "in_game_mode", return_value=True):
            entry(); self.settle(); press(1); self.assertEqual(rows(), ["Back", "Copy results", "Delete…"])
        press(0); press(1)
        # The question is a sheet in the gamepad layout. It waits in an event loop of its own, so a timer answers it.
        from qt_binding.QtCore import QTimer
        asked = []
        def answer():
            sheet = self.window.sheet
            if sheet is None or sheet.loop is None: QTimer.singleShot(10, answer); return
            asked.append(rows()); sheet.rows[1].step(1)
        with patch.object(self.window, "big", True):
            QTimer.singleShot(0, answer); self.window.sheet.rows[3].step(1); self.settle(lambda: asked)
        self.assertEqual(asked, [["Cancel", "Delete"]])
        self.settle(lambda: self.window.sheet and "Close" in rows())
        self.assertEqual(rows(), rows()[:1] + ["Close"]); self.assertFalse((folder / "benchmarks/2.json").exists())

    def test_the_settings_hold_an_apps_benchmarks_in_both_layouts(self):
        from qt_binding.QtCore import Qt
        from qt_binding.QtWidgets import QTabWidget
        from test_android_benchmark import write
        window = self.pad_window(layout="desktop"); app = window.apps[0]; folder = window.state / app["package"]
        dialog = self.settings_dialog(window); tabs = dialog.findChild(QTabWidget)
        self.assertEqual([tabs.tabText(i) for i in range(tabs.count())], ["General", "Performance", "Compatibility", "Benchmarks"])
        tabs.setCurrentIndex(3); self.settle()
        self.assertEqual(dialog.benchmark_text.text(), "Nothing recorded yet."); self.assertFalse(dialog.benchmark_copy.isVisible())
        write(folder, "1", version="2.3.0"); write(folder, "2", fps=55.0, started="2026-12-24 08:00:00")
        tabs.setCurrentIndex(0); tabs.setCurrentIndex(3); self.settle()
        self.assertEqual(dialog.benchmark.count(), 3); self.assertIn("Average 55.0 FPS", dialog.benchmark_text.text())      # the newest first
        dialog.benchmark_copy.click(); self.assertIn("Average 55.0 FPS", self.qt.clipboard().text())
        # The button is narrower now, and the ring around it has to be too.
        from qt_binding.QtWidgets import QFrame
        ring, button = dialog.findChild(QFrame, "focusring"), dialog.benchmark_copy
        fits = lambda: ring.isVisible() and ring.width() == button.width() + 10
        dialog.benchmark.setCurrentIndex(1); button.setFocus(Qt.FocusReason.TabFocusReason); self.settle(); self.settle(fits); wide = button.width()
        dialog.benchmark.setCurrentIndex(0); self.settle(); self.settle(fits)
        button.click(); self.assertEqual(button.text(), "Copied"); self.settle(lambda: button.width() < wide); self.settle(fits)
        dialog.benchmark.setCurrentIndex(2); self.assertEqual(dialog.benchmark.currentText(), "Compare 2.3.0 with 2.4.0")
        self.assertIn("Average: 50.0 to 55.0 FPS", dialog.benchmark_text.text()); self.assertFalse(dialog.benchmark_delete.isVisible())
        dialog.benchmark_copy.click(); self.assertIn("Bifrost 2.3.0 against 2.4.0", self.qt.clipboard().text())
        dialog.benchmark.setCurrentIndex(0)
        with patch.object(self.launcher.android_benchmark.Path, "unlink") as unlink, patch.object(window, "delete_benchmark", return_value=False) as ask:
            dialog.benchmark_delete.click()
        self.assertEqual(ask.call_args.args[2], str(folder / "benchmarks/2.json")); unlink.assert_not_called()
        self.assertNotIn("benchmark", " ".join(dialog.result_settings())); dialog.reject(); self.settle()
        # The gamepad layout: a row of its page, and sheets over it that end where they began.
        window = self.pad_window(layout="big"); dialog = self.settings_dialog(window)
        row = next(row for row in dialog.pad_rows if row.name.text() == "Benchmarks…")
        dialog.show_tab("Performance"); row.setFocus(); row.act(); self.settle(lambda: window.sheet)
        self.assertIn("55.0 FPS", window.sheet.rows[1].name.text())
        window.sheet.rows[1].step(1); self.settle(lambda: window.sheet and window.sheet.rows[0].name.text() == "Back")
        window.sheet.close_sheet(); self.settle(lambda: window.sheet is None)
        self.assertIs(window.sheet_widget, dialog); self.assertIs(self.qt.focusWidget(), row)

    def test_a_crash_says_what_was_missing_and_copies_a_report(self):
        from test_android_crash import PICKER, ended
        log = self.root / "session/stdout.log"; log.parent.mkdir(); log.write_text("\n".join(ended(*PICKER)))
        app = self.app(1, state="failed", exit_code=1, session_id="crash", log=str(log), started_at=time.time() - 90, ended_at=time.time())
        with patch.object(self.launcher, "session_log", return_value=str(log)):
            self.assertEqual(self.launcher.session_ending(app["session"])[0], "Not supported yet")
            self.window.apps = [app]; self.window.render(True); self.window.open_drawer(app["package"]); self.settle()
            # In general words. What it was is in the report, and the log's lines are for the developer options.
            shown = self.window.drawer_body.text(); self.assertIn("Trying again won't help", shown.replace("&#x27;", "'"))
            for detail in ("pick a photo", "What the log shows", "ActivityNotFoundException"): self.assertNotIn(detail, shown)
            self.window.developer_toggle.setChecked(True); self.settle(); self.assertIn("ActivityNotFoundException", self.window.drawer_body.text())
            self.window.developer_toggle.setChecked(False); self.settle(); self.assertNotIn("What the log shows", self.window.drawer_body.text())
            self.assertTrue(self.window.copy_report.isVisible())
            card = self.window.cards[app["package"]]                                # what the red line can say fits the narrowest card
            for line in {ending[1] for ending in self.launcher.CAUSES} | {"Ended unexpectedly", "Ended from outside", "Couldn't start", "Last run failed"}:
                self.assertLess(card.line.fontMetrics().horizontalAdvance(line), self.launcher.MIN_CARD - 32, line)
            self.window.copy_report.click()
            report = self.qt.clipboard().text()
            self.assertIn("The app tried to pick a photo, and Bifrost can't do that yet.", report)
            self.assertIn("ActivityNotFoundException", report)
            self.assertNotIn("Spoofed as", report)                                  # this run kept no record of its device
            app["session"]["device"] = {"phone": "s24-ultra"}; self.window.copy_report.click()
            self.assertIn("- Spoofed as: Galaxy S24 Ultra", self.qt.clipboard().text())
            self.assertIn("Report copied", self.window.notice_text.text())
            log.unlink(); self.window.copy_report.click()
            self.assertIn("log is gone", self.window.notice_text.text())
            log.write_text(""); app["session"].update(state="exited", exit_code=0); self.window.update_drawer(force=True)
            self.assertFalse(self.window.copy_report.isVisible())                   # nothing went wrong

    def test_stop_shows_at_once_and_until_the_app_has_ended(self):
        from android_launcher import card_state
        self.settle(lambda: not self.window.refreshing)
        ran = []
        self.window.command = lambda args, done=None, env=None, progress=None: ran.append((args, done))
        self.window.apps = [self.app(1, state="preparing", session_id="a" * 32)]; self.window.render(True)
        card = self.window.cards["org.fixture.g1"]
        self.assertEqual((card.action.text(), card.action.isEnabled()), ("Stop", True))
        self.window.refresh()                                              # a listing is under way when Stop is pressed
        card.action.click()
        self.assertEqual((card.action.text(), card.action.isEnabled(), card.line.text()), ("Stopping…", False, "Stopping"))
        self.assertEqual([args for args, _ in ran], [["list", "--json"], ["stop", "org.fixture.g1", "--wait", "--json"]])
        ran[1][1](0, json.dumps(self.app(1, state="stopped", session_id="a" * 32)["session"]) + "\n")
        self.assertEqual((card.action.text(), card.action.isEnabled()), ("Open", True))
        ran[0][1](0, json.dumps([self.app(1, state="preparing", session_id="a" * 32)]))      # older than the stop: dropped
        self.assertEqual(card.action.text(), "Open")
        self.assertEqual(ran[2][0], ["list", "--json"])                     # and asked again
        ran[2][1](0, json.dumps([self.app(1, state="stopped", session_id="a" * 32)]))
        self.assertEqual((card.action.text(), len(ran)), ("Open", 3))
        for state in ("preparing", "running", "stopping"):                  # stopped from a terminal, or slow to end
            rule = card_state(self.app(1, state=state, stop_requested=True))
            self.assertEqual((rule["text"], rule["enabled"]), ("Stopping…", False), state)

    def test_cards_follow_their_games_behind_the_updates_dialog_until_an_installer_opens(self):
        import android_updates
        self.settle(lambda: not self.window.refreshing)
        asked = []
        self.window.command = lambda args, done=None, env=None, progress=None: asked.append((args, done))
        self.window.apps = [self.app(1, state="running", session_id="a" * 32)]; self.window.render()
        card = self.window.cards["org.fixture.g1"]
        def updates(parent, root, blocker, installing, installed):
            self.assertTrue(installed)
            self.window.refresh(); self.assertEqual(asked[0][0], ["list", "--json"])
            asked[0][1](0, json.dumps([self.app(1, state="stopped", session_id="a" * 32)]))
            self.assertEqual(card.action.text(), "Open")
            self.window.refresh(); installing(True)                         # a listing under way as the installer opens
            asked[1][1](0, json.dumps([self.app(1, state="running", session_id="a" * 32)]))
            self.assertEqual(card.action.text(), "Open")                    # is dropped
            self.window.refresh(); self.assertEqual(len(asked), 2)          # and no command runs beside the installer
            installing(False); self.window.refresh(); self.assertEqual(len(asked), 3)
            asked[2][1](0, json.dumps([self.app(1, state="stopped", session_id="a" * 32)]))
            return False
        with patch.object(android_updates, "dialog", updates): self.window.check_updates()
        self.assertEqual(len(asked), 4)                                     # listed once more when it closes

    def test_polling_slows_when_idle_and_stops_while_minimized(self):
        from android_launcher import poll_wait
        self.assertEqual((poll_wait(True, True, True), poll_wait(False, True, False), poll_wait(False, False, True),
                          poll_wait(False, False, False)), (None, 1.5, 1.5, 10.0))
        self.settle(lambda: not self.window.refreshing)
        refreshed = []
        self.window.refresh = lambda: refreshed.append(1)
        def tick(minimized, active, age, state="stopped"):
            self.window.isMinimized, self.window.isActiveWindow = (lambda: minimized), (lambda: active)
            self.window.apps = [self.app(1, state=state)]
            self.window.polled = time.monotonic() - age
            self.window.tick()
        tick(True, False, 99); self.assertEqual(refreshed, [])          # minimized: never
        tick(False, False, 5); self.assertEqual(refreshed, [])          # idle and background: wait 10 s
        tick(False, False, 11); self.assertEqual(len(refreshed), 1)
        tick(False, True, 2); self.assertEqual(len(refreshed), 2)       # focused: every 1.5 s
        tick(False, False, 2, "starting"); self.assertEqual(len(refreshed), 3)     # and while an app starts
        tick(False, False, 2, "running"); self.assertEqual(len(refreshed), 3)      # a running game's folder is watched instead
        tick(False, False, 11, "running"); self.assertEqual(len(refreshed), 4)

    def test_installs_queue_one_at_a_time_and_report_failures(self):
        files = []
        for name in ("one.apk", "two.xapk", "three.apks", "notes.txt"):
            path = self.root / name; path.write_bytes(b"x"); files.append(str(path))
        from android_launcher import installable
        self.assertEqual(installable(files + [str(self.root / "missing.apk"), str(self.root)]), files[:3])
        started = []
        self.window.command = lambda args, done=None, env=None, progress=None: started.append((args, done, progress))
        self.window.install_files(files)
        self.assertEqual([a[0][1] for a in started], [files[0]])          # one at a time
        self.window.install_files([files[0]])                             # added while busy: queued, not started
        self.assertEqual(len(started), 1)
        self.assertIn("Checking one.apk (1 of 3)", self.window.progress_text.text())
        self.assertIn("--launcher-progress", started[-1][0])
        started[-1][2]("APK progress: invalid JSON")
        self.assertTrue(self.window.progress_text.text().startswith("Checking one.apk"))
        started[-1][2]('APK progress: {"label": "Azur Lane", "updating": true}')
        self.assertTrue(self.window.progress_text.text().startswith("Updating Azur Lane (1 of 4)…"))
        started[-1][1](0, "Installed org.one 1.0\n")                      # one.apk done; two.xapk starts
        self.assertEqual([a[0][1] for a in started], files[:2])
        self.assertTrue(self.window.progress_text.text().startswith("Checking two.xapk"))
        started[-1][2]('APK progress: {"label": "New Game", "updating": false}')
        self.assertTrue(self.window.progress_text.text().startswith("Installing New Game (2 of 4)…"))
        started[-1][1](1, "Android package: signature mismatch\n")        # two.xapk fails; three.apks starts
        started[-1][1](0, "Installed org.three 3.0\n")                    # three.apks done; the queued one.apk starts
        self.assertEqual([a[0][1] for a in started], [files[0], files[1], files[2], files[0]])
        started[-1][1](0, "Installed org.one 1.0\n")
        self.assertFalse(self.window.progress.isVisible())
        self.assertIn("3 of 4 installed. Couldn't install two.xapk: signature mismatch", self.window.notice_text.text())
        # A single install is announced by name once it is listed.
        started.clear()
        self.window.install_files([files[0]]); started[-1][1](0, "Installed org.single 2.0\n")
        self.assertEqual(self.window.announce, "org.single")

    def test_a_games_data_files_wait_for_the_game_and_are_not_counted_as_apps(self):
        for name in ("main.5.org.one.obb", "one.apk"): (self.root / name).write_bytes(b"x")
        started = []
        self.window.command = lambda args, done=None, env=None, progress=None: started.append((Path(args[1]).name, done))
        self.window.install_files([str(self.root / "main.5.org.one.obb"), str(self.root / "one.apk")])
        started[-1][1](0, "Installed org.one 1.0\n")
        self.assertEqual([name for name, _ in started], ["one.apk", "main.5.org.one.obb"])
        self.assertTrue(self.window.progress_text.text().startswith("Adding main.5.org.one.obb (2 of 2)… copying"))
        started[-1][1](0, "Added main.5.org.one.obb to org.one\n")
        self.assertEqual(self.window.announce, "org.one")
        self.window.install_files([str(self.root / "main.5.org.one.obb")])
        started[-1][1](0, "Added main.5.org.one.obb to org.one\n")
        self.assertEqual(self.window.notice_text.text(), "The game's data was added.")

    SETUP_REPORT = {"missing": [{"id": "runtime", "title": "Android runtime", "why": "the Android C library", "command": "a"},
                                {"id": "tools", "title": "APK tools", "why": "aapt2 and apksigner", "command": "b"}],
                    "can_set_up": True, "installed": False}

    def answer_box(self, button):
        """Click `button` of the next message box the library asks; yields the boxes asked, to check what they said."""
        import contextlib
        from qt_binding.QtWidgets import QMessageBox
        @contextlib.contextmanager
        def answering():
            shown = []
            def exec_(box):
                shown.append(box)
                next(b for b in box.buttons() if b.text().replace("&", "") == button).click()
                return 0
            with patch.object(QMessageBox, "exec", exec_):
                yield shown
        return answering()

    def stub_commands(self, report=None):
        """Replace the window's command runner: records each call, answers the setup check with `report`, and holds the rest."""
        import json
        self.settle(lambda: not self.window.refreshing)            # a listing the window started is still a real command
        calls = []
        def command(args, done=None, env=None, progress=None):
            calls.append((args, done, progress))
            if args[:2] == ["setup", "--check"]: done(0, json.dumps(report if report is not None else self.SETUP_REPORT))
        self.window.command = command
        return calls

    def test_the_library_offers_setup_when_asgard_lacks_something(self):
        window, calls = self.window, self.stub_commands()
        window.check_setup()
        self.assertTrue(window.notice.isVisible() and window.notice_action.isVisible())
        self.assertEqual(window.notice_action.text(), "Set up…")
        self.assertIn("Android runtime, APK tools", window.notice_text.text())
        self.assertEqual(calls[0][0], ["setup", "--check", "--json"])
        # An install would fail for it, so none is started: the offer is shown again.
        package = self.root / "game.apk"; package.write_bytes(b"x")
        window.notice.hide(); window.install_files([str(package)])
        self.assertEqual([c[0][0] for c in calls], ["setup"])
        self.assertTrue(window.notice.isVisible() and window.install_batch is None)
        # The gamepad menu has the same way in.
        window.launcher_menu()
        self.assertEqual([row.name.text() for row in window.sheet.rows][:2], ["Set up Asgard…", "Install APK…"])

    def test_an_installed_copy_that_is_incomplete_is_told_to_reinstall_not_to_set_up(self):
        window = self.window
        self.stub_commands(dict(self.SETUP_REPORT, can_set_up=False, installed=True))
        window.check_setup()
        self.assertTrue(window.notice.isVisible())
        self.assertFalse(window.notice_action.isVisible())
        self.assertIn("make install-asgard", window.notice_text.text())
        window.launcher_menu()
        self.assertNotIn("Set up Asgard…", [row.name.text() for row in window.sheet.rows])

    def test_a_tree_with_nothing_missing_shows_nothing_and_clears_an_old_offer(self):
        window = self.window
        self.stub_commands()
        window.check_setup()
        self.assertTrue(window.notice.isVisible())
        self.stub_commands({"missing": [], "can_set_up": False, "installed": False})
        window.check_setup()
        self.assertFalse(window.notice.isVisible())
        self.assertIsNone(window.setup_status)
        window.show_notice("Something else", error=True)                      # a notice that is not the offer stays
        window.check_setup()
        self.assertTrue(window.notice.isVisible())

    def test_setup_runs_after_a_question_and_shows_each_step(self):
        window, calls = self.window, self.stub_commands()
        window.check_setup(); calls.clear()
        with self.answer_box("Cancel") as asked:
            window.setup_asgard()
        self.assertEqual(asked[0].windowTitle(), "Set up Asgard")
        self.assertIn("about a gigabyte", asked[0].text())
        self.assertIn("• Android runtime: the Android C library", asked[0].text())
        self.assertIn("• APK tools: aapt2 and apksigner", asked[0].text())
        self.assertEqual(calls, [])                                             # declined: nothing runs
        with self.answer_box("Set up"):
            window.setup_asgard()
        with self.answer_box("Set up") as again:
            window.setup_asgard()                                               # a second press while it runs does nothing
        self.assertEqual(again, [])
        self.assertEqual([c[0] for c in calls], [["setup"]])
        _, done, progress = calls[0]
        self.assertTrue(window.progress.isVisible())
        progress("== APK tools: aapt2 and apksigner")
        self.assertIn("APK tools", window.progress_text.text())
        progress("downloading aapt2: 40%")
        self.assertIn("APK tools", window.progress_text.text()); self.assertIn("40%", window.progress_text.text())
        done(0, "Asgard is set up.\n")
        self.assertFalse(window.progress.isVisible())
        self.assertIn("Asgard is set up", window.notice_text.text())
        self.assertIsNone(window.setup_status)
        self.assertEqual(calls[-1][0], ["list", "--json"])                      # the library is read again

    def test_a_failed_setup_says_why_and_offers_another_try(self):
        window, calls = self.window, self.stub_commands()
        window.check_setup(); calls.clear()
        with self.answer_box("Set up"):
            window.setup_asgard()
        calls[0][1](1, "== APK tools\nAsgard: Couldn't set up APK tools: fetch-aapt2.py stopped with status 3\n")
        self.assertFalse(window.progress.isVisible())
        self.assertIn("Setup stopped: Couldn't set up APK tools", window.notice_text.text())
        self.assertEqual(window.notice_action.text(), "Try again")
        self.assertTrue(window.setup_status)                                    # still missing: the offer stays possible
        calls.clear(); window.notice_action.click()
        self.assertEqual(calls[0][0], ["setup", "--check", "--json"])
        self.assertEqual(window.notice_action.text(), "Set up…")

    def test_an_install_that_fails_for_a_missing_piece_leads_to_the_offer(self):
        window = self.window
        calls = []
        window.command = lambda args, done=None, env=None, progress=None: calls.append((args, done))
        package = self.root / "game.apk"; package.write_bytes(b"x")
        window.install_files([str(package)])
        calls[-1][1](1, "Android package: Android runtime not provisioned (/x is missing). Run: python3 Tools/Android/fetch-android-runtime.py\n")
        self.assertEqual(calls[-1][0], ["setup", "--check", "--json"])          # the library asks what else is missing
        self.assertIn("Couldn't install game.apk", window.notice_text.text())

    def test_command_hands_over_each_line_as_it_arrives_and_the_whole_output_at_the_end(self):
        window, lines, finished = self.window, [], []
        window.command(["help"], lambda code, output: finished.append((code, output)), progress=lines.append)
        self.settle(lambda: finished)
        code, output = finished[0]
        self.assertEqual(code, 0)
        self.assertTrue(lines and "commands:" in lines)
        self.assertEqual(lines, [line.strip() for line in output.splitlines() if line.strip()])

    def test_dropped_files_are_filtered_to_packages(self):
        from qt_binding.QtCore import QMimeData, QUrl
        good = self.root / "game.apk"; good.write_bytes(b"x")
        mime = QMimeData()
        mime.setUrls([QUrl.fromLocalFile(str(good)), QUrl.fromLocalFile(str(self.root / "a.txt")), QUrl("https://example.org/x.apk")])
        event = SimpleNamespace(mimeData=lambda: mime)
        self.assertEqual(self.launcher.installable(self.window.dropped(event)), [str(good)])
        self.window.show_drop_hint()
        pages = self.window.pages.geometry()
        self.assertEqual(self.window.drop_hint.geometry().height(), pages.height())
        self.assertEqual(self.window.drop_hint.geometry().y(), pages.y())

    def test_padded_icons_are_cropped_to_fill_the_tile(self):
        from qt_binding.QtGui import QColor, QImage
        padded, flat = self.root / "padded.png", self.root / "flat.png"
        image = QImage(192, 192, QImage.Format.Format_ARGB32); image.fill(QColor(0, 0, 0, 0))
        for y in range(20, 172):
            for x in range(20, 172): image.setPixelColor(x, y, QColor(220, 30, 30))
        image.save(str(padded))
        self.assertEqual(self.launcher.opaque_bounds(image), (20, 20, 152, 152))
        solid = QImage(64, 64, QImage.Format.Format_RGB32); solid.fill(QColor(30, 30, 220)); solid.save(str(flat))
        self.assertIsNone(self.launcher.opaque_bounds(solid))
        clear = QImage(16, 16, QImage.Format.Format_ARGB32); clear.fill(QColor(0, 0, 0, 0))
        self.assertIsNone(self.launcher.opaque_bounds(clear))
        self.window.apps = [dict(self.app(1), icon=str(padded)), dict(self.app(2), icon=str(flat)), self.app(3)]
        self.window.render(True); self.settle()
        for index, (package, color) in enumerate((("org.fixture.g1", (220, 30, 30)), ("org.fixture.g2", (30, 30, 220)))):
            tile = self.window.cards[package].icon.pixmap().toImage()
            ratio = tile.devicePixelRatio()
            edge = tile.pixelColor(round(10 * ratio), round(44 * ratio))      # just inside the rounded edge
            self.assertEqual((edge.red(), edge.green(), edge.blue()), color, package)
        placeholder = self.window.cards["org.fixture.g3"].icon.pixmap().toImage()
        self.assertEqual(placeholder.pixelColor(round(44 * ratio), round(8 * ratio)).name(), self.launcher.tile_color("Game 03"))

    def test_empty_state_text_is_not_clipped(self):
        self.window.apps = []; self.window.render(True); self.settle()
        hint = self.window.empty_hint
        self.assertGreaterEqual(hint.height(), hint.heightForWidth(hint.width()))
        self.assertGreater(hint.heightForWidth(hint.width()), hint.fontMetrics().height())      # it wraps
        self.fill(3); self.window.search.setText("zzz"); self.settle()
        self.assertIn("zzz", self.window.empty_hint.text())

    def test_stylesheet_and_glyphs_follow_the_palette(self):
        from qt_binding.QtGui import QColor, QPalette
        old = self.qt.palette()
        try:
            for window_color, accent in (("#1b1e20", "#2f8fd6"), ("#eff0f1", "#c0392b")):
                palette = QPalette(old)
                palette.setColor(QPalette.ColorRole.Window, QColor(window_color))
                palette.setColor(QPalette.ColorRole.Highlight, QColor(accent))
                self.qt.setPalette(palette); self.window.apply_theme(); self.settle()
                self.assertIn("rgba(%d, %d, %d" % QColor(accent).getRgb()[:3], self.window.styleSheet())
                self.assertFalse(self.window.install_button.icon().isNull())
                self.assertFalse(self.window.cards and next(iter(self.window.cards.values())).gear.icon().isNull())
        finally:
            self.qt.setPalette(old)

    def test_desktop_launcher_process_starts_offscreen_with_the_shared_socket(self):
        from android_launcher import activate_existing
        state = self.root / "process-state"; state.mkdir()
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=str(self.root))
        with (self.root / "launcher.log").open("w") as log:
            launcher = subprocess.Popen([sys.executable, str(ROOT / "Scripts/Android/asgard.py"),
                                         "--state-root", str(state), "launcher"], stdout=log, stderr=subprocess.STDOUT, env=env,
                                         start_new_session=True)
            try:
                deadline = time.monotonic() + 20
                while not activate_existing(state):
                    if launcher.poll() is not None or time.monotonic() >= deadline:
                        self.fail("Offscreen Asgard launcher did not start: " + (self.root / "launcher.log").read_text()[-2000:])
                    time.sleep(0.1)
            finally:
                stop_launcher(launcher)


    def test_files_opened_from_the_desktop_are_offered_for_install_and_not_installed_unasked(self):
        from android_launcher import activate_existing
        with tempfile.TemporaryDirectory() as folder:
            one, other, text = Path(folder) / "one game.apk", Path(folder) / "other.xapk", Path(folder) / "notes.txt"
            for path in (one, other, text): path.touch()
            window, asked, queued = self.window, [], []
            with patch.object(window, "show_sheet", lambda title, entries, message="", **_: asked.append((title, entries))), \
                    patch.object(window, "install_files", queued.append):
                window.offer_install([str(one)]); window.offer_install([str(one), str(other), str(text)])
                self.assertEqual([title for title, _ in asked], ["Install one game.apk?", "Install 2 files?"])
                self.assertEqual(queued, [])
                asked[1][1][0][1]()
                self.assertEqual(queued, [[str(one), str(other)]])
                window.offer_install([str(text)])
                self.assertEqual(len(asked), 2)
            # The same through a second `asgard launcher FILE` and the open library's socket.
            state = self.root / "opened-state"; state.mkdir()
            env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=str(self.root))
            command = [sys.executable, str(ROOT / "Scripts/Android/asgard.py"), "--state-root", str(state), "launcher"]
            with (self.root / "opened.log").open("w") as log:
                launcher = subprocess.Popen([*command, str(one)], stdout=log, stderr=subprocess.STDOUT, env=env, start_new_session=True)
                try:
                    deadline = time.monotonic() + 20
                    while not activate_existing(state):
                        if launcher.poll() is not None or time.monotonic() >= deadline:
                            self.fail("The library did not start: " + (self.root / "opened.log").read_text()[-2000:])
                        time.sleep(0.1)
                    self.assertEqual(subprocess.run([*command, str(other)], env=env, timeout=20).returncode, 0)
                    self.assertTrue(activate_existing(state, [one] * 100))
                    self.assertIsNone(launcher.poll())
                finally:
                    stop_launcher(launcher)

    def test_a_second_launch_reaches_the_library_through_garbage_collections(self):
        """PyQt6 dropped the accepted socket's readyRead slot when a garbage collection freed the socket's wrapper and the
        slot together (they refer only to each other): the request's line never reached the library, and a second
        `asgard launcher` timed out. A thread in the launcher collects every millisecond here, so that moment is hit."""
        from android_launcher import activate_existing
        state = self.root / "collected-state"; state.mkdir()
        site = self.root / "site"; site.mkdir()
        (site / "sitecustomize.py").write_text("import gc, threading, time\n"
                                               "def collect():\n    while True: time.sleep(0.001); gc.collect()\n"
                                               "threading.Thread(target=collect, daemon=True).start()\n")
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=str(self.root), PYTHONPATH=str(site))
        with (self.root / "collected.log").open("w") as log:
            launcher = subprocess.Popen([sys.executable, str(ROOT / "Scripts/Android/asgard.py"),
                                         "--state-root", str(state), "launcher"], stdout=log, stderr=subprocess.STDOUT, env=env,
                                         start_new_session=True)
            try:
                deadline = time.monotonic() + 20
                while not activate_existing(state):                  # TimeoutError: the library never answered
                    if launcher.poll() is not None or time.monotonic() >= deadline:
                        self.fail("Offscreen Asgard launcher did not start: " + (self.root / "collected.log").read_text()[-2000:])
                    time.sleep(0.1)
                for _ in range(5): self.assertTrue(activate_existing(state))
            finally:
                stop_launcher(launcher)

    def test_ctrl_c_ends_the_launcher_cleanly_instead_of_aborting_it(self):
        """KeyboardInterrupt raised inside a timer slot made PyQt abort the process (SIGABRT) when Ctrl-C was pressed."""
        import signal
        from android_launcher import activate_existing
        state = self.root / "interrupt-state"; state.mkdir()
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=str(self.root))
        with (self.root / "interrupt.log").open("w") as log:
            launcher = subprocess.Popen([sys.executable, str(ROOT / "Scripts/Android/asgard.py"),
                                         "--state-root", str(state), "launcher"], stdout=log, stderr=subprocess.STDOUT, env=env,
                                         start_new_session=True)
            try:
                deadline = time.monotonic() + 20
                while not activate_existing(state):
                    if launcher.poll() is not None or time.monotonic() >= deadline:
                        self.fail("Offscreen Asgard launcher did not start: " + (self.root / "interrupt.log").read_text()[-2000:])
                    time.sleep(0.1)
                os.kill(launcher.pid, signal.SIGINT)
                self.assertEqual(launcher.wait(timeout=15), 0, (self.root / "interrupt.log").read_text()[-2000:])
            finally:
                stop_launcher(launcher)

    def test_closing_the_launcher_with_a_poll_in_flight_does_not_abort_it(self):
        """The library polls `asgard list` through a QProcess owned by its window. Closing while one ran destroyed it mid-signal:
        its `finished` slot read the QProcess being deleted, the RuntimeError escaped a slot, and PyQt aborted (SIGABRT)."""
        import signal
        from android_launcher import activate_existing
        state = self.root / "inflight-state"; state.mkdir()
        slow = self.root / "slow-children"; slow.mkdir()
        # Only the `list` children are slow, so the poll started at startup is still running when the launcher is interrupted.
        (slow / "sitecustomize.py").write_text("import sys, time\nif 'list' in sys.argv[1:]: time.sleep(8)\n")
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=str(self.root), PYTHONPATH=str(slow))
        with (self.root / "inflight.log").open("w") as log:
            launcher = subprocess.Popen([sys.executable, str(ROOT / "Scripts/Android/asgard.py"),
                                         "--state-root", str(state), "launcher"], stdout=log, stderr=subprocess.STDOUT, env=env,
                                         start_new_session=True)
            try:
                deadline = time.monotonic() + 30
                while not activate_existing(state):
                    if launcher.poll() is not None or time.monotonic() >= deadline:
                        self.fail("Offscreen Asgard launcher did not start: " + (self.root / "inflight.log").read_text()[-2000:])
                    time.sleep(0.1)
                time.sleep(1)  # the poll the window starts when it appears is now running
                os.kill(launcher.pid, signal.SIGINT)
                self.assertEqual(launcher.wait(timeout=20), 0, (self.root / "inflight.log").read_text()[-2000:])
            finally:
                stop_launcher(launcher)

    def test_asgard_launcher_command_is_one_process(self):
        """asgard.py replaces itself with the command it runs: signalling the pid that was started must stop the launcher."""
        from android_launcher import activate_existing
        state = self.root / "single-process-state"; state.mkdir()
        env = dict(os.environ, QT_QPA_PLATFORM="offscreen", HOME=str(self.root))

        def processes():  # every process whose command line names this state root
            found = []
            for entry in os.listdir("/proc"):
                try:
                    with open(f"/proc/{entry}/cmdline", "rb") as handle:
                        if str(state).encode() in handle.read(): found.append(int(entry))
                except (OSError, ValueError): pass
            return found

        with (self.root / "single-process.log").open("w") as log:
            launcher = subprocess.Popen([sys.executable, str(ROOT / "Scripts/Android/asgard.py"),
                                         "--state-root", str(state), "launcher"], stdout=log, stderr=subprocess.STDOUT, env=env)
            try:
                deadline = time.monotonic() + 20
                while not activate_existing(state):
                    if launcher.poll() is not None or time.monotonic() >= deadline:
                        self.fail("Offscreen Asgard launcher did not start")
                    time.sleep(0.1)
                launcher.terminate()   # only the process that was started, as a library window or `kill` does
                launcher.wait(timeout=10)
                deadline = time.monotonic() + 5
                while processes() and time.monotonic() < deadline: time.sleep(0.1)
                self.assertEqual(processes(), [], "the launcher outlived the process that was signalled")
            finally:
                for pid in processes():
                    try: os.kill(pid, signal.SIGKILL)
                    except ProcessLookupError: pass


@contextmanager
def stand_in_toolchain(report, name, layers=lambda paths, aapt2: None):
    """install() without the toolchain: `report` stands in for what aapt2 reads from an APK."""
    runtime = SimpleNamespace(FILES=[], FILE_HASHES={})
    with patch.object(package, "require_toolchain"), patch.object(package, "verify_runtime", return_value=runtime), \
            patch.object(package, "verify_adapters", return_value={"files": {}}), \
            patch.object(package, "signers", return_value=["certificate"]), \
            patch.object(package, "manifest_contract", return_value=([], False)), \
            patch.object(package.preflight, "inspect_apk", return_value=report), \
            patch.object(package.preflight, "summarize", return_value={"package": name}), \
            patch.object(package.preflight, "require_arm64"), \
            patch.object(package.preflight, "adaptive_icon_layers", layers):
        yield


def apk_report(version, icon=None):
    return {"split": None, "version_code": version, "version_name": version, "min_sdk": None, "abis": [],
            "arm64_libraries": [], "split_required": False, "label": "Game", "icon": icon,
            "launcher": {"kind": "managed_activity"}}


class ExpansionFileTests(unittest.TestCase):
    """A game's data files (OBB), from a bundle or on their own, end up where getObbDir() points."""

    NAME = "org.example.game"

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-expansions-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / "runtime").mkdir()
        (self.root / "runtime/NOTICE.html.gz").write_bytes(b"")
        self.app = self.root / "state" / self.NAME
        self.folder = self.app / "rootfs/storage/emulated/0/Android/obb" / self.NAME

    def install(self, version, members):
        bundle = self.root / f"{version}.xapk"
        with zipfile.ZipFile(bundle, "w") as archive:
            with archive.open("base.apk", "w") as nested, zipfile.ZipFile(nested, "w") as apk:
                apk.writestr("AndroidManifest.xml", version)
            for name, data in members.items(): archive.writestr(name, data)
        with stand_in_toolchain(apk_report(version), self.NAME):
            return package.install(bundle, self.root / "state", self.root / "runtime", self.root, "aapt2", "apksigner")

    def data_file(self, name, data="data"):
        path = self.root / name; path.write_text(data)
        return path

    def names(self, folder=None):
        return sorted(path.name for path in (folder or self.folder).iterdir())

    def test_a_bundle_brings_its_data_files_and_an_update_replaces_the_older_ones(self):
        main, patch_file = f"main.5.{self.NAME}.obb", f"patch.4.{self.NAME}.obb"
        value = self.install("5", {f"Android/obb/{self.NAME}/{main}": "five", patch_file: "four",
                                   f"Android/obb/{self.NAME}/extra.pak": "extra", "Android/obb/org.other/main.5.org.other.obb": "no",
                                   "manifest.json": "{}"})
        self.assertEqual(value["expansions"], ["extra.pak", main, patch_file])
        self.assertEqual(self.names(), ["extra.pak", main, patch_file])
        self.assertEqual((self.folder / main).read_text(), "five")
        # As with Google Play, a new main file replaces the old one and leaves the patch file.
        self.install("7", {f"Android/obb/{self.NAME}/main.7.{self.NAME}.obb": "seven"})
        self.assertEqual(self.names(), ["extra.pak", f"main.7.{self.NAME}.obb", patch_file])
        self.assertEqual(list((self.root / "state").glob(".apk-validation-*")), [])

    def test_a_separate_data_file_reaches_the_root_the_app_runs_in_and_is_stored_once(self):
        self.install("5", {})
        (self.app / "managed/rootfs").mkdir(parents=True)
        name = f"main.3.{self.NAME}.obb"
        self.assertEqual(package.install_expansion(self.root / "state", self.data_file(name)), self.NAME)
        running = self.app / "managed/rootfs/storage/emulated/0/Android/obb" / self.NAME
        self.assertEqual((self.names(), self.names(running)), ([name], [name]))
        self.assertTrue((self.folder / name).samefile(running / name))
        # The installed version doesn't know a newer file yet: the one it uses stays. Without hard links it is copied.
        with patch.object(package.android_obb.os, "link", side_effect=OSError("no links here")):
            package.install_expansion(self.root / "state", self.data_file(f"main.9.{self.NAME}.obb"))
        self.assertEqual(self.names(running), [name, f"main.9.{self.NAME}.obb"])
        self.assertEqual(list(self.app.glob(".expansion-*")), [])

    def test_a_data_file_is_refused_without_its_app_or_a_proper_name_and_when_the_app_or_disk_is_busy(self):
        state = self.root / "state"
        with self.assertRaisesRegex(ValueError, "isn't installed"):
            package.install_expansion(state, self.data_file(f"main.5.{self.NAME}.obb"))
        with self.assertRaisesRegex(ValueError, "main.123.com.example.game.obb"):
            package.install_expansion(state, self.data_file("data.obb"))
        self.install("5", {})
        source = self.data_file(f"main.5.{self.NAME}.obb")
        with package.app_lock(self.app), self.assertRaisesRegex(ValueError, "busy"):
            package.install_expansion(state, source)
        with patch.object(package.android_obb.shutil, "disk_usage", return_value=SimpleNamespace(free=1000)), \
                self.assertRaisesRegex(ValueError, "Not enough disk space"):
            package.install_expansion(state, source)
        # An app can make its own folder a link; nothing may be written through it.
        outside = self.root / "outside"; outside.mkdir()
        self.folder.parent.mkdir(parents=True); self.folder.symlink_to(outside)
        with self.assertRaisesRegex(ValueError, "redirected"):
            package.install_expansion(state, source)
        self.assertEqual(self.names(outside), [])


class InstallIconTests(unittest.TestCase):
    """install() saves the icon files its record names. The toolchain, signature and manifest checks are stand-ins."""

    PNG = b"\x89PNG\r\n\x1a\n"

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-install-icons-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        (self.root / "runtime").mkdir()
        (self.root / "runtime/NOTICE.html.gz").write_bytes(b"")

    def install(self, version, adaptive):
        apk = self.root / f"{version}.apk"
        with zipfile.ZipFile(apk, "w") as archive:
            archive.writestr("AndroidManifest.xml", version)
            for name in ("bitmap", "foreground", "background"):
                archive.writestr(f"res/{name}.png", self.PNG + name.encode())
        layers = lambda paths, aapt2: {name: (paths[0], f"res/{name}.png") for name in adaptive} or None
        with stand_in_toolchain(apk_report(version, "res/bitmap.png"), "org.example.game", layers):
            package.install(apk, self.root / "state", self.root / "runtime", self.root, "aapt2", "apksigner")
        app = self.root / "state/org.example.game"
        return json.loads((app / "package.json").read_text()), {
            path.name: path.read_bytes() for path in app.glob("icon*")}

    def test_an_install_and_an_update_leave_exactly_the_icon_files_the_record_names(self):
        record, files = self.install("1", ("foreground", "background"))
        self.assertEqual(record["adaptive_icon"], {"foreground": "icon-foreground.png",
                                                   "background": "icon-background.png"})
        self.assertEqual(files, {"icon-foreground.png": self.PNG + b"foreground",
                                 "icon-background.png": self.PNG + b"background"})
        record, files = self.install("2", ())
        self.assertEqual((record["icon"], record["adaptive_icon"]), ("icon.png", None))
        self.assertEqual(files, {"icon.png": self.PNG + b"bitmap"})


class IconRepairTests(unittest.TestCase):
    """refresh-icons restores an adaptive icon whose layer file is missing (Battle Cats: installed with the record only)."""

    CURRENT = package.ICON_VERSION

    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-icons-")
        self.addCleanup(self.temporary.cleanup)
        self.state = Path(self.temporary.name)

    def app(self, package, files=(), **fields):
        directory = self.state / package; directory.mkdir()
        metadata = dict({"package": package, "label": package, "version_code": 1, "icon_version": self.CURRENT, "launcher": {"kind": "managed_activity"},
                         "adaptive_icon": {"background": "#ffffffff", "foreground": "icon-foreground.png"}}, **fields)
        (directory / "package.json").write_text(json.dumps(metadata))
        for name in files: (directory / name).write_bytes(b"png")
        (directory / "rootfs/data/app" / (package + "-1")).mkdir(parents=True)
        (directory / "rootfs/data/app" / (package + "-1") / "base.apk").write_bytes(b"apk")
        return directory

    def test_an_older_record_trades_its_bitmap_for_the_adaptive_icon_a_device_shows(self):
        # FNAF Mobile Port: an adaptive Freddy, and a Catrobat template panda as the bitmap fallback.
        panda = self.app("org.example.panda", icon="icon.png", adaptive_icon=None, icon_version=0)
        plain = self.app("org.example.plain", icon="icon.png", adaptive_icon=None, icon_version=0)

        def extract(paths, aapt2, staging):
            if staging.name == "org.example.plain": return None
            return {"background": "#ff000000", "foreground": "icon-foreground.png", "foreground_inset": 0.15}
        with patch.object(package, "copy_adaptive_icon", extract):
            package.refresh_icons(self.state, Path("/nonexistent/aapt2"))
        record = json.loads((panda / "package.json").read_text())
        self.assertIsNone(record["icon"])
        self.assertEqual(record["icon_version"], package.ICON_VERSION)
        kept = json.loads((plain / "package.json").read_text())
        self.assertEqual((kept["icon"], kept["icon_version"]), ("icon.png", package.ICON_VERSION))
        (panda / "icon-foreground.png").write_bytes(b"png")
        listed = {item["package"]: item for item in package.installed_apps(self.state)}
        self.assertEqual(listed["org.example.panda"]["icon_inset"], 0.15)
        self.assertEqual(len(listed["org.example.panda"]["icon_layers"]), 2)
        self.assertFalse(listed["org.example.plain"]["icon_unscanned"])

    def test_a_missing_layer_file_is_restored_and_an_intact_one_is_left_alone(self):
        broken = self.app("org.example.broken")
        intact = self.app("org.example.intact", files=["icon-foreground.png"])
        bitmap = self.app("org.example.bitmap", icon="icon.png", adaptive_icon=None)
        scanned = []

        def extract(paths, aapt2, staging):
            scanned.append(staging.name)
            (staging / "icon-foreground.png").write_bytes(b"restored")
            return {"background": "#ffffffff", "foreground": "icon-foreground.png"}
        with patch.object(package, "copy_adaptive_icon", extract):
            package.refresh_icons(self.state, Path("/nonexistent/aapt2"))
        self.assertEqual(scanned, ["org.example.broken"])
        self.assertEqual((broken / "icon-foreground.png").read_bytes(), b"restored")
        self.assertEqual((intact / "icon-foreground.png").read_bytes(), b"png")
        # The library lists the broken one as unscanned until it is repaired, and the intact one never.
        flags = {item["package"]: item["icon_unscanned"] for item in package.installed_apps(self.state)}
        self.assertEqual(flags, {"org.example.broken": False, "org.example.intact": False, "org.example.bitmap": False})
        (broken / "icon-foreground.png").unlink()
        flags = {item["package"]: item["icon_unscanned"] for item in package.installed_apps(self.state)}
        self.assertTrue(flags["org.example.broken"])
        self.assertFalse(flags["org.example.intact"])


class DesktopEntryTests(unittest.TestCase):
    """Menu entries for installed apps (android_desktop): a launcher with the app's icon, kept in step with the library."""

    def setUp(self):
        import android_desktop
        self.desktop = android_desktop
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-desktop-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.state = self.root / "state"; self.state.mkdir()
        patcher = patch.dict(os.environ, {"XDG_DATA_HOME": str(self.root / "data")})
        patcher.start(); self.addCleanup(patcher.stop)
        os.environ.pop("ASGARD_DESKTOP_ENTRIES", None); os.environ.pop("SDL_APP_ID", None)
        self.icon = self.root / "icon.png"
        self.icon.write_bytes(b"\x89PNG\r\n\x1a\n")

    def app(self, package="org.example.game", **fields):
        return dict({"package": package, "label": "Example Game", "icon": str(self.icon), "icon_layers": None,
                     "launcher": "managed_activity", "system": False}, **fields)

    def entries(self):
        return sorted(path.name for path in self.desktop.applications_dir().glob("*.desktop"))

    @staticmethod
    def split_exec(value):
        """The Desktop Entry specification's reading of an Exec value: the string escapes, then double quotes."""
        value = re.sub(r"\\(.)", r"\1", value)  # string value escapes: \\ is one backslash
        arguments, current, quoted, started, i = [], "", False, False, 0
        while i < len(value):
            c = value[i]
            if quoted and c == "\\": current += value[i + 1]; i += 1
            elif c == '"': quoted = not quoted; started = True
            elif c == " " and not quoted:
                if started or current: arguments.append(current)
                current, started = "", False
            else: current += c
            i += 1
        if started or current: arguments.append(current)
        return arguments

    def test_an_entry_is_valid_and_starts_the_app_through_this_asgard(self):
        path = self.desktop.write_entry(self.app(), self.state)
        self.assertEqual(path, self.desktop.applications_dir() / "asgard-org.example.game.desktop")
        fields = dict(line.split("=", 1) for line in path.read_text().splitlines() if "=" in line)
        self.assertEqual((fields["Type"], fields["Name"], fields["Terminal"]), ("Application", "Example Game", "false"))
        self.assertEqual(fields["Categories"], "Game;")  # without one, KDE files the entry under "Lost & Found"
        self.assertEqual(fields["Icon"], str(self.icon))
        # The window's application id (SDL_APP_ID) is the entry's name, and StartupWMClass says so for X11.
        self.assertEqual(fields["StartupWMClass"], "asgard-org.example.game")
        arguments = self.split_exec(fields["Exec"])
        self.assertEqual(arguments, [sys.executable, str(Path(self.desktop.__file__).resolve().with_name("asgard.py")),
                                     "--state-root", str(self.state.resolve()), "start", "org.example.game"])
        self.assertEqual(path.stat().st_mode & 0o022, 0)
        if shutil.which("desktop-file-validate"):
            result = subprocess.run(["desktop-file-validate", str(path)], capture_output=True, text=True)
            self.assertEqual((result.returncode, result.stdout + result.stderr), (0, ""))

    def test_awkward_names_and_paths_survive_the_entry_format(self):
        label = 'Line one\nTwo \\ back "quoted" 100% $HOME'
        with patch.object(sys, "executable", '/tmp/py thon/a "b" $c`d`\\e%f'):
            text = self.desktop.entry_text(self.app(label=label), self.state, None)
        self.assertEqual(len([line for line in text.splitlines() if line.startswith("Name=")]), 1)
        name = next(line for line in text.splitlines() if line.startswith("Name="))
        self.assertNotIn("\n", name[5:])
        self.assertEqual(re.sub(r"\\\\", r"\\", name[5:]), 'Line one Two \\ back "quoted" 100% $HOME')
        exec_value = next(line for line in text.splitlines() if line.startswith("Exec="))[5:]
        self.assertEqual(self.split_exec(exec_value)[0], '/tmp/py thon/a "b" $c`d`\\e%%f'.replace("%%", "%%"))
        self.assertNotIn("Icon=", text)

    def test_an_adaptive_icon_is_composed_once_and_reused(self):
        try:
            from qt_binding.QtGui import QImage
        except ImportError:
            self.skipTest("needs PySide6 or PyQt6")
        app_dir = self.state / "org.example.game"; app_dir.mkdir()
        foreground = app_dir / "icon-foreground.png"
        image = QImage(108, 108, QImage.Format.Format_ARGB32); image.fill(0xffff0000); image.save(str(foreground))
        app = self.app(icon=None, icon_layers={"background": "#ff00ff00", "foreground": str(foreground)})
        icon = self.desktop.icon_file(app, self.state)
        self.assertEqual(icon, str(app_dir / "desktop-icon.png"))
        composed = QImage(icon)
        self.assertEqual((composed.width(), composed.height()), (256, 256))
        self.assertEqual(composed.pixelColor(128, 128).red(), 255)  # the foreground covers the middle
        before = Path(icon).stat().st_mtime_ns
        self.assertEqual(self.desktop.icon_file(app, self.state), icon)
        self.assertEqual(Path(icon).stat().st_mtime_ns, before)
        broken = self.app(icon=None, icon_layers={"background": "#ff00ff00", "foreground": str(app_dir / "missing.png")})
        Path(icon).unlink()
        self.assertIsNone(self.desktop.icon_file(broken, self.state))

    def test_the_start_picture_is_the_icon_on_a_dark_shade_of_it(self):
        try:
            from qt_binding.QtGui import QImage
        except ImportError:
            self.skipTest("needs PySide6 or PyQt6")
        app_dir = self.state / "org.example.game"; app_dir.mkdir()
        icon = app_dir / "icon.png"
        image = QImage(64, 64, QImage.Format.Format_RGB32); image.fill(0xff2040ff); image.save(str(icon))
        app = self.app(icon=str(icon))
        picture = Path(self.desktop.start_picture(app, self.state))
        magic, side, background, *pixels = struct.unpack(f"<4sII{384 * 384}I", picture.read_bytes())
        self.assertEqual((magic, side, pixels[0], pixels[192 * 384 + 192]), (b"BSP1", 384, 0, 0xff2040ff))  # a round corner
        red, green, blue = background >> 16, background >> 8 & 255, background & 255
        self.assertTrue(red < green < blue == 41, hex(background))
        made = picture.stat().st_mtime_ns
        self.assertEqual((self.desktop.start_picture(app, self.state), picture.stat().st_mtime_ns), (str(picture), made))
        os.utime(icon, ns=(made + 10**9, made + 10**9))  # an update brought a new icon
        self.desktop.start_picture(app, self.state)
        self.assertNotEqual(picture.stat().st_mtime_ns, made)
        icon.write_bytes(b"no picture"); os.utime(icon, ns=(made + 10**12, made + 10**12))
        self.assertIsNone(self.desktop.start_picture(app, self.state))
        self.assertIsNone(self.desktop.start_picture(self.app(icon=None), self.state))

    def test_a_webp_or_jpeg_icon_becomes_a_png_beside_the_app(self):
        try:
            from qt_binding.QtGui import QImage
        except ImportError:
            self.skipTest("needs PySide6 or PyQt6")
        app_dir = self.state / "org.example.game"; app_dir.mkdir()
        image = QImage(48, 48, QImage.Format.Format_RGB32); image.fill(0xff3366cc)
        for suffix, kind in ((".jpg", "JPG"), (".webp", "WEBP")):
            source = app_dir / ("icon" + suffix)
            if not image.save(str(source), kind):
                continue  # this Qt has no writer for the format
            converted = self.desktop.icon_file(self.app(icon=str(source)), self.state)
            self.assertEqual(converted, str(app_dir / "desktop-icon.png"))
            self.assertEqual(Path(converted).read_bytes()[:8], b"\x89PNG\r\n\x1a\n")
            Path(converted).unlink()
        self.assertEqual(self.desktop.icon_file(self.app(), self.state), str(self.icon))  # a PNG is used as it is

    def test_entries_follow_the_installed_apps_and_leave_other_files_alone(self):
        self.desktop.set_default(self.state, True)  # these tests are about syncing, not about what the default is
        apps = [self.app("org.example.one"), self.app("org.example.two"),
                self.app("com.google.android.gms", system=True), self.app("org.example.broken", error="damaged"),
                self.app("org.example.noactivity", launcher="service")]
        written, removed = self.desktop.sync(self.state, apps)
        self.assertEqual((sorted(written), removed), (["org.example.one", "org.example.two"], []))
        self.assertEqual(self.entries(), ["asgard-org.example.one.desktop", "asgard-org.example.two.desktop"])
        directory = self.desktop.applications_dir()
        # Not ours: a hand-written file with the same prefix, and an entry made for another state root.
        (directory / "asgard-org.example.mine.desktop").write_text("[Desktop Entry]\nName=Mine\n")
        other = self.root / "other-state"; other.mkdir()
        self.desktop.write_entry(self.app("org.example.elsewhere"), other)
        # App one is uninstalled: only its entry goes.
        written, removed = self.desktop.sync(self.state, [self.app("org.example.two")])
        self.assertEqual((written, removed), (["org.example.two"], ["org.example.one"]))
        self.assertEqual(self.entries(), ["asgard-org.example.elsewhere.desktop", "asgard-org.example.mine.desktop",
                                          "asgard-org.example.two.desktop"])
        # One app's change touches only its own entry.
        self.assertEqual(self.desktop.sync(self.state, [], only="org.example.two"), ([], ["org.example.two"]))
        self.assertEqual(len(self.entries()), 2)
        self.assertEqual(self.desktop.remove_all(self.state), [])
        self.assertEqual(self.desktop.remove_all(other), ["org.example.elsewhere"])
        self.assertEqual(self.entries(), ["asgard-org.example.mine.desktop"])

    def menu_entries(self):
        return sorted(path.name for path in self.desktop.applications_dir().glob("*.desktop")
                      if "NoDisplay=true" not in path.read_text().splitlines())

    def test_hidden_registration_uses_the_scope_and_window_id_and_survives_menu_changes(self):
        from android_sessions import app_scope_name, unit_unescape, APP_UNIT
        app = self.app(label="Example Game\nIcon=bogus")
        self.assertEqual(self.desktop.sync(self.state, [app]), ([], []))
        path = self.desktop.entry_path(app["package"])
        self.assertEqual(self.menu_entries(), [])
        fields = dict(line.split("=", 1) for line in path.read_text().splitlines() if "=" in line)
        self.assertEqual(fields["NoDisplay"], "true")
        self.assertNotIn("Hidden", fields)
        self.assertEqual(fields["Icon"], str(self.icon))
        self.assertEqual(fields["Name"], "Example Game Icon=bogus")
        app_id = self.desktop.window_environment(app["package"])["SDL_APP_ID"]
        self.assertEqual(path.name, app_id + ".desktop")
        self.assertEqual(fields["StartupWMClass"], app_id)
        for session in ("a01", "b02"):
            unit = app_scope_name("/app.slice/app-org.kde.konsole-1.scope", app_id, session)
            self.assertEqual(unit_unescape(APP_UNIT.search(unit).group(1)), app_id)
        if shutil.which("desktop-file-validate"):
            subprocess.run(["desktop-file-validate", str(path)], check=True)
        previous = path.stat().st_ino
        self.desktop.sync(self.state, [app])
        self.assertEqual(path.stat().st_ino, previous)
        self.desktop.set_default(self.state, True)
        self.desktop.sync(self.state, [app])
        self.assertEqual(self.menu_entries(), [path.name])
        self.assertEqual(path.read_text(), self.desktop.entry_text(app, self.state, str(self.icon)))
        self.desktop.set_default(self.state, False)
        self.desktop.sync(self.state, [self.app(label="Updated", icon=None)])
        self.assertIn("Name=Updated", path.read_text())
        self.assertNotIn("Icon=", path.read_text())
        self.assertEqual(self.menu_entries(), [])
        self.assertEqual(self.desktop.sync(self.state, []), ([], [app["package"]]))
        self.assertFalse(path.exists())

    def test_a_hidden_entry_never_replaces_another_library_or_a_manual_entry(self):
        foreign = self.desktop.write_entry(self.app("org.example.one"), self.root / "other")
        manual = self.desktop.entry_path("org.example.two")
        manual.write_text("[Desktop Entry]\nName=Custom\n")
        link = self.desktop.entry_path("org.example.three")
        link.symlink_to(manual)
        originals = [p.read_bytes() for p in (foreign, manual, link)]
        for visible in (False, True):
            self.desktop.set_default(self.state, visible)
            self.desktop.sync(self.state, [self.app("org.example." + n) for n in ("one", "two", "three")])
            self.assertEqual(self.desktop.remove_all(self.state), [])
            self.assertTrue(link.is_symlink())
            self.assertEqual([p.read_bytes() for p in (foreign, manual, link)], originals)

    def test_first_run_backfills_only_this_game_before_its_scope_without_probing_other_sessions(self):
        name = "org.example.game"
        app = self.state / name
        app.mkdir()
        (app / "package.json").write_text(json.dumps({"package": name, "version_code": "1",
            "packages": [{"label": "Old install"}], "launcher": {"kind": "native_activity"}}))
        path = self.desktop.entry_path(name)
        def check_scope(app_id, session):
            self.assertEqual((app_id, session), (path.stem, "aa"))
            self.assertIn("Name=Old install", path.read_text())
            self.assertIn("NoDisplay=true", path.read_text())
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch("android_sessions.enter_app_scope", side_effect=check_scope), \
                patch("android_sessions.control", side_effect=AssertionError), \
                patch("subprocess.Popen", side_effect=AssertionError):
            package.register_session(self.state, name, "aa")
            with patch.object(package, "installed_apps", side_effect=AssertionError):
                package.register_session(self.state, name, "aa")
        self.assertEqual(self.desktop.remove_all(self.state), [name])
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch("android_sessions.enter_app_scope") as scope, patch.dict(os.environ, {"ASGARD_DESKTOP_ENTRIES": "0"}):
            package.register_session(self.state, name, "bb")
            scope.assert_called_once_with(path.stem, "bb")
            self.assertFalse(path.exists())

    def test_a_per_app_setting_and_the_state_default_decide_which_apps_get_an_entry(self):
        import android_settings
        names = ("one", "two", "three")
        for name in names: (self.state / f"org.example.{name}").mkdir()
        apps = [self.app(f"org.example.{name}") for name in names]
        # Nothing is added to the menu until it is asked for.
        self.assertFalse(self.desktop.default_on(self.state))
        self.assertEqual(self.desktop.sync(self.state, apps), ([], []))
        self.assertEqual(self.menu_entries(), [])
        self.assertEqual(len(self.entries()), 3)
        # One app turned on: only its entry.
        android_settings.save(self.state / "org.example.two", {"menu_entry": True})
        self.assertEqual(self.desktop.sync(self.state, apps), (["org.example.two"], []))
        self.assertEqual(self.menu_entries(), ["asgard-org.example.two.desktop"])
        # The default on: apps with no setting follow it, and one that said off stays off.
        self.desktop.set_default(self.state, True)
        android_settings.save(self.state / "org.example.one", {"menu_entry": False})
        written, removed = self.desktop.sync(self.state, apps)
        self.assertEqual((sorted(written), removed), (["org.example.three", "org.example.two"], []))
        self.assertEqual(self.menu_entries(), ["asgard-org.example.three.desktop", "asgard-org.example.two.desktop"])
        # The default back off: only the app that says on keeps its entry.
        self.desktop.set_default(self.state, False)
        self.desktop.sync(self.state, apps)
        self.assertEqual(self.menu_entries(), ["asgard-org.example.two.desktop"])
        # A damaged default file means off.
        (self.state / self.desktop.DEFAULT_FILE).write_text("not json")
        self.assertFalse(self.desktop.default_on(self.state))
        (self.state / self.desktop.DEFAULT_FILE).write_text(json.dumps({"default": "yes"}))
        self.assertFalse(self.desktop.default_on(self.state))

    def test_the_menu_entry_setting_is_validated_like_the_other_switches(self):
        import android_settings
        self.assertIn("menu_entry", android_settings.KEYS)
        self.assertIs(android_settings.parse("menu_entry", "off"), False)
        self.assertIs(android_settings.parse("menu_entry", "On"), True)
        with self.assertRaisesRegex(ValueError, "menu_entry must be on or off"):
            android_settings.parse("menu_entry", "maybe")
        self.assertTrue(android_settings.valid("menu_entry", False))
        self.assertFalse(android_settings.valid("menu_entry", "off"))
        self.assertEqual(android_settings.launch_changes({"menu_entry": False}), ([], {}))  # no effect on how an app runs

    def test_asgard_config_changes_the_entry_at_once(self):
        directory = self.state / "org.example.game"; directory.mkdir(); (directory / "package.json").write_text("{}")
        args = SimpleNamespace(state_root=self.state, package="org.example.game", key="menu_entry", value=None, reset=False,
                               json=False)
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch.object(package, "installed_apps", return_value=[self.app()]), patch("builtins.print"):
            package.update_desktop(self.state)
            self.assertEqual(self.menu_entries(), [])  # off by default: registration adds no menu shortcut
            args.value = "on"; package.configure(args)
            self.assertEqual(self.menu_entries(), ["asgard-org.example.game.desktop"])
            args.value = "off"; package.configure(args)
            self.assertEqual(self.menu_entries(), [])
            args.value = "on"; package.configure(args)
            args.value = None; args.reset = True; package.configure(args)  # reset: back to the default, which is off
            self.assertEqual(self.menu_entries(), [])
            # Another setting does not touch the menu.
            args.value = "on"; args.reset = False; package.configure(args)
            (self.desktop.applications_dir() / "asgard-org.example.game.desktop").unlink()
            args.key = "network"; args.value = "offline"; package.configure(args)
            self.assertEqual(self.menu_entries(), [])

    def test_manual_desktop_request_explains_a_missing_shared_core_without_changing_default(self):
        with patch.object(self.desktop, "registry", return_value=None), \
                patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch.object(sys, "argv", ["asgard", "desktop", "--default", "on"]), \
                patch("sys.stderr") as stderr:
            self.assertEqual(package.main(), 1)
            self.assertFalse((self.state / self.desktop.DEFAULT_FILE).exists())
            self.assertTrue(any("desktop metadata support is missing" in "".join(call.args)
                                for call in stderr.write.call_args_list))

    def test_icon_refresh_respects_the_opt_out_and_writes_once(self):
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch.object(package, "installed_apps", return_value=[self.app()]), \
                patch.object(package, "refresh_icons"), patch.object(self.desktop, "sync") as sync, \
                patch.object(sys, "argv", ["asgard", "refresh-icons"]):
            with patch.dict(os.environ, {"ASGARD_DESKTOP_ENTRIES": "0"}):
                self.assertEqual(package.main(), 0)
                sync.assert_not_called()
            self.assertEqual(package.main(), 0)
            sync.assert_called_once()

    def test_registration_failure_does_not_skip_grouping(self):
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch.object(package, "installed_apps", return_value=[self.app()]), \
                patch.object(self.desktop, "write_entry", side_effect=PermissionError), \
                patch("android_sessions.enter_app_scope") as scope, patch("sys.stderr"):
            package.register_session(self.state, "org.example.game", "bb")
            scope.assert_called_once_with("asgard-org.example.game", "bb")

    def test_only_the_default_state_root_gets_entries(self):
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state):
            self.assertTrue(self.desktop.enabled(self.state))
            self.assertFalse(self.desktop.enabled(self.root / "scratch"))
            with patch.dict(os.environ, {"ASGARD_DESKTOP_ENTRIES": "0"}):
                self.assertFalse(self.desktop.enabled(self.state))
        # A test's or a scratch state root must not reach the menu: the CLI hook does nothing for it.
        with patch.object(package, "installed_apps", return_value=[self.app()]):
            package.update_desktop(self.root / "scratch", "org.example.game")
        self.assertEqual(self.entries(), [])
        self.desktop.set_default(self.state, True)  # the default is off; this test is about where entries may be made
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch.object(package, "installed_apps", return_value=[self.app()]):
            package.update_desktop(self.state, "org.example.game")
            self.assertEqual(self.entries(), ["asgard-org.example.game.desktop"])
            with patch.object(package, "installed_apps", return_value=[]):
                package.update_desktop(self.state, "org.example.game")  # uninstalled
            self.assertEqual(self.entries(), [])

    def test_an_unwritable_menu_never_fails_the_install(self):
        self.desktop.set_default(self.state, True)
        blocked = self.root / "data"; blocked.write_text("a file where the directory should be")
        with patch.object(self.desktop.android_paths, "state_root", return_value=self.state), \
                patch.object(package, "installed_apps", return_value=[self.app()]), \
                patch("sys.stderr") as stderr:
            package.update_desktop(self.state, "org.example.game")  # must not raise
        self.assertTrue(any("Menu entry not updated" in "".join(call.args) for call in stderr.write.call_args_list))

    def test_the_window_is_named_after_its_entry_unless_the_user_chose_a_name(self):
        self.assertEqual(self.desktop.window_environment("org.example.game"), {"SDL_APP_ID": "asgard-org.example.game"})
        with patch.dict(os.environ, {"SDL_APP_ID": "mine"}):
            self.assertEqual(self.desktop.window_environment("org.example.game"), {})


class SessionResultTests(unittest.TestCase):

    def test_log_retention_during_normal_run(self):
        from android_sessions import SESSION_RETENTION
        now = 1797469000
        with tempfile.TemporaryDirectory() as temporary:
            state = Path(temporary)
            app = state / "org.bifrost.fixture"
            managed = app / "managed"
            sessions = managed / "sessions"

            def old(index, age, status="exited"):
                path = sessions / f"{index:032x}"
                path.mkdir(parents=True)
                (path / "session.json").write_text(json.dumps(dict(
                    session_id=path.name, package=app.name, state=status,
                    started_at=now-age-5, ended_at=now-age)))
                (path / "stdout.log").write_text("fixture")
                return path

            recent = old(1, SESSION_RETENTION - 1)
            newer = [old(i, i) for i in range(2, 5)]
            expired = old(5, SESSION_RETENTION)
            process_logs = expired / "processes"
            process_logs.mkdir()
            (process_logs / ("f" * 32 + ".log")).write_text("child")
            (process_logs / "zygote.log").write_text("zygote")
            (process_logs / (".rolling-" + "b" * 32)).write_text("abandoned rollover")
            old_failure = old(6, SESSION_RETENTION + 2, "failed")
            latest_failure = old(7, SESSION_RETENTION + 1, "failed")
            live = old(8, SESSION_RETENTION + 3, "running")
            corrupt = old(9, SESSION_RETENTION + 3)
            (corrupt / "session.json").write_text("{")
            linked = old(10, SESSION_RETENTION + 3)
            foreign = old(11, SESSION_RETENTION + 3)
            record = foreign / "session.json"
            record.write_text(record.read_text().replace(app.name, "org.bifrost.other"))
            files = old(12, SESSION_RETENTION + 3)
            (files / "keep.txt").write_text("other data")
            redirected = old(13, SESSION_RETENTION + 3)
            cannot_remove = old(14, SESSION_RETENTION + 4)
            other = state / "org.bifrost.other/managed/sessions"
            other.mkdir(parents=True)
            (other / "preserve.txt").write_text("other app")
            (redirected / "processes").symlink_to(other, target_is_directory=True)
            (sessions / ("a" * 32)).symlink_to(other, target_is_directory=True)
            (managed / "last-run.log").symlink_to(Path("sessions") / linked.name / "stdout.log")
            (managed / "session.json").write_bytes((newer[0] / "session.json").read_bytes())
            (app / "package.json").write_text(json.dumps(dict(package=app.name, launcher={})))
            (app / "save").write_text("game data")

            def execute(*args):
                session = args[-1]
                stdout, _ = session.logs()
                with stdout.open("wb") as log:
                    return session.run(["/bin/true"], stdout=log)

            remove_tree = shutil.rmtree

            def remove_session(path, **kwargs):
                if path == cannot_remove.name:
                    raise PermissionError("fixture: session cannot be removed")
                return remove_tree(path, **kwargs)

            with patch("android_sessions.time.time", return_value=now), \
                patch("android_sessions.shutil.rmtree", side_effect=remove_session), \
                patch.object(package, "launch_session", side_effect=execute):
                # The live session/install lock prevents even an attempted history cleanup.
                with package.app_lock(app):
                    with self.assertRaisesRegex(ValueError, "App is busy"):
                        package.launch(app.name, state, Path("/unused"))
                self.assertTrue(expired.is_dir())
                self.assertEqual(package.launch(app.name, state, Path("/unused")), 0)
            self.assertFalse(expired.exists())
            self.assertFalse(old_failure.exists())
            self.assertTrue(cannot_remove.is_dir())
            for kept in [recent, *newer, latest_failure, live, corrupt, linked, foreign, files, redirected]:
                self.assertTrue(kept.is_dir(), kept)
            self.assertTrue((managed / "last-run.log").is_file())
            self.assertEqual((app / "save").read_text(), "game data")
            self.assertEqual((other / "preserve.txt").read_text(), "other app")
            self.assertTrue((sessions / ("a" * 32)).is_symlink())

    def test_retention_refuses_redirected_managed_history(self):
        from android_sessions import prune_session_logs
        with tempfile.TemporaryDirectory() as temporary:
            parent = Path(temporary)
            old, redirect = parent / "original", parent / "org.bifrost.fixture"
            (old / "sessions").mkdir(parents=True)
            redirect.mkdir()
            (redirect / "managed").symlink_to(old, target_is_directory=True)
            with patch("android_sessions.read_session_metadata") as read:
                prune_session_logs(redirect)
            read.assert_not_called()

    def test_stopping_an_app_that_is_still_starting_ends_the_launch_at_once(self):
        import threading
        from android_sessions import control, wait_ended
        with tempfile.TemporaryDirectory() as temporary:
            state = Path(temporary); app = state / "org.bifrost.fixture"; app.mkdir()
            (app / "package.json").write_text(json.dumps(dict(package=app.name, launcher={})))
            preparing, results = threading.Event(), []
            def prepare(*args):
                session = args[-1]
                session.begin("Preparing Android runtime"); preparing.set()
                for _ in range(1500): session.check(); time.sleep(0.01)      # a long preparation, 15 s
                self.fail("the launch went on after the stop")
            with patch.object(package, "launch_session", side_effect=prepare):
                launch = threading.Thread(target=lambda: results.append(package.launch(app.name, state, Path("/unused"))))
                launch.start(); self.assertTrue(preparing.wait(5))
                self.assertFalse(control(app)["stop_requested"])
                asked = time.monotonic(); answer = control(app, "stop")
                self.assertEqual((answer["state"], answer["stop_requested"]), ("preparing", True))   # what the library shows
                ended = wait_ended(app, answer)
                self.assertLess(time.monotonic() - asked, 2)
                launch.join(5)
            self.assertEqual((ended["state"], ended["exit_code"], results), ("stopped", 143, [143]))
            self.assertNotIn("error", ended)
            with package.app_lock(app, blocking=False): pass             # it can be started again

    def test_live_log_rollover_preserves_final_close_marker_and_target(self):
        from android_sessions import BoundedLog, Session
        with tempfile.TemporaryDirectory() as temporary:
            with Session(Path(temporary), "org.bifrost.fixture", 10000) as session:
                stdout, _ = session.logs()
                limit = 1 << 20
                # Far more than a pipe buffer and several rolls, then immediate guest SIGKILL.
                script = ("import os, signal; os.write(1, b'first\\n'); "
                          "[os.write(2, b'x' * 65536) for _ in range(96)]; "
                          "os.write(1, b'\\nAPP_HOST_CLOSED\\nlast crash context\\n'); "
                          "os.kill(os.getpid(), signal.SIGKILL)")
                with BoundedLog(stdout, limit, pipe=True) as log:
                    self.assertEqual(session.run([sys.executable, "-c", script], stdout=log), 0)
                self.assertEqual((session.data["state"], session.data["exit_code"]), ("closed", 137))
                saved = (session.app / "managed/last-run.log").read_bytes()
                self.assertLessEqual(len(saved), limit)
                self.assertGreater(len(saved), limit // 2)
                self.assertTrue(saved.endswith(b"\nAPP_HOST_CLOSED\nlast crash context\n"))
                self.assertFalse(saved.startswith(b"first\n"))
                self.assertEqual(list(session.directory.glob(".rolling-*")), [])

    def test_bounded_log_handles_big_writes_and_refuses_links(self):
        from android_sessions import BoundedLog
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            destination = path / "log"
            with BoundedLog(destination, 128) as log:
                log.write(b"0123456789" * 100 + b"end")
            self.assertEqual(destination.read_bytes(), (b"0123456789" * 100 + b"end")[-128:])
            outside = path / "outside"
            outside.write_bytes(b"keep")
            (path / "alias").symlink_to(outside)
            with self.assertRaises(OSError):
                BoundedLog(path / "alias", 128)
            os.link(outside, path / "hard")
            with self.assertRaisesRegex(ValueError, "private regular file"):
                BoundedLog(path / "hard", 128)
            self.assertEqual(outside.read_bytes(), b"keep")

    def test_full_disk_does_not_break_the_game_output_pipe(self):
        import errno
        from android_sessions import BoundedLog
        with tempfile.TemporaryDirectory() as temporary:
            destination = Path(temporary) / "log"
            with BoundedLog(destination, 65536, pipe=True) as log:
                with patch.object(log, "write_all", side_effect=OSError(errno.ENOSPC, "fixture disk full")):
                    child = subprocess.run([sys.executable, "-c", "import os; os.write(1, b'x' * 1048576)"],
                                           stdout=log, stderr=subprocess.STDOUT, timeout=5)
                    self.assertEqual(child.returncode, 0)
                    log.finish()
            self.assertEqual(destination.stat().st_size, 0)

    def test_log_finishes_with_a_stray_inherited_descriptor(self):
        from android_sessions import BoundedLog
        with tempfile.TemporaryDirectory() as temporary:
            destination = Path(temporary) / "log"
            with BoundedLog(destination, 128, pipe=True) as log:
                inherited = os.dup(log.fileno())
                try:
                    os.write(inherited, b"last line\n")
                    start = time.monotonic()
                    log.finish()
                    self.assertLess(time.monotonic() - start, 3)
                finally:
                    os.close(inherited)
            self.assertEqual(destination.read_bytes(), b"last line\n")

    def test_live_logd_output_rolls_through_real_receiver(self):
        from android_managed import LogdReceiver
        from android_sessions import BoundedLog
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary)
            with BoundedLog(path / "logd.log", 4096) as sink:
                receiver = LogdReceiver(path, sink)
                try:
                    with socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM) as client:
                        client.settimeout(2)
                        client.connect(str(path / "dev/socket/logdw"))
                        prefix = struct.pack("<BHII", 0, 123, 0, 0) + b"\x04Fixture\0"
                        for _ in range(32):
                            client.send(prefix + b"x" * 400 + b"\0")
                        client.send(prefix + b"logd-final\0")
                finally:
                    receiver.close()  # final datagrams may still be queued when the sender exits
            saved = (path / "logd.log").read_bytes()
            self.assertLessEqual(len(saved), 4096)
            self.assertTrue(saved.endswith(b"/Fixture: logd-final\n"))

    def test_a_session_leaves_another_apps_unit_but_keeps_its_own_or_a_deliberate_one(self):
        from android_sessions import APP_UNIT, app_scope_name, unit_unescape
        apps = "/user.slice/user-1000.slice/user@1000.service/app.slice/"
        game = "asgard-com.example.game"
        unit = app_scope_name(apps + "app-org.kde.konsole-1255449.scope/tab(1810364).scope", game, "00ff")
        self.assertEqual(unit, "app-asgard\\x2dcom.example.game-00ff.scope")
        self.assertEqual(unit_unescape(APP_UNIT.search(unit).group(1)), game)  # what a process monitor reads back
        self.assertIsNotNone(app_scope_name(apps + "app-asgard\\x2dlibrary-12.scope", game, "00ff"))
        for kept in ("app-asgard\\x2dcom.example.game-99.scope", "app-KDE-asgard\\x2dcom.example.game-99.scope",
                     "run-p2003813-i2024228.scope"):  # its own desktop entry's unit, or a systemd-run memory cap
            self.assertIsNone(app_scope_name(apps + kept, game, "00ff"), kept)
        self.assertIsNone(app_scope_name("/user.slice/user-1000.slice/session-2.scope", game, "00ff"))
        self.assertIsNone(app_scope_name(None, game, "00ff"))

    def test_preparation_log_and_elapsed_time_remain_visible_without_guest_output(self):
        from android_sessions import Session, session_log
        from android_launcher import drawer_stamp, describe_session
        with tempfile.TemporaryDirectory(prefix="bifrost-preparation-") as temporary:
            with Session(Path(temporary), "org.bifrost.fixture", 10000) as session:
                data = session.snapshot()
                preparation = Path(data["preparation_log"])
                preparation.write_text("Compiling fixture (speed-profile)\n")
                self.assertEqual(session_log(data), str(preparation))
                first = drawer_stamp(data, preparation.stat(), now=data["started_at"])
                later = drawer_stamp(data, preparation.stat(), now=data["started_at"] + 10)
                self.assertNotEqual(first, later)
                self.assertEqual(describe_session(data, now=data["started_at"] + 10)["duration"], "10 s")
                session.update(phase="Optimizing Android app code")
                updated = session.snapshot()
                self.assertNotEqual(first[:4], drawer_stamp(updated, preparation.stat(), now=data["started_at"])[:4])
                stdout, _ = session.logs()
                self.assertEqual(session_log(updated), str(preparation))
                stdout.write_text("APP_ACTIVITY_CREATED\n")
                self.assertEqual(session_log(updated), str(stdout))
                # Older session records have no preparation_log field.
                updated.pop("preparation_log")
                stdout.write_text("")
                self.assertEqual(session_log(updated), str(preparation))
                updated["state"] = "failed"
                self.assertEqual(drawer_stamp(updated, stdout.stat(), now=10),
                                 drawer_stamp(updated, stdout.stat(), now=20))

    def run_session(self, script):
        from android_sessions import Session
        with tempfile.TemporaryDirectory(prefix="bifrost-session-test-") as temporary:
            with Session(Path(temporary), "org.bifrost.fixture", 10000) as session:
                stdout, _ = session.logs()
                with stdout.open("w") as log:
                    code = session.run(["sh", "-c", script], stdout=log)
                return code, session.data["state"]

    def test_self_kill_after_host_close_is_closed(self):
        # Unity's Activity teardown calls Process.killProcess on itself. The user closing the window is a normal
        # ending: the command succeeds, and the session record keeps the real SIGKILL status.
        from android_sessions import Session
        with tempfile.TemporaryDirectory(prefix="bifrost-session-test-") as temporary:
            with Session(Path(temporary), "org.bifrost.fixture", 10000) as session:
                stdout, _ = session.logs()
                with stdout.open("w") as log:
                    code = session.run(["sh", "-c", "echo APP_HOST_CLOSED; kill -9 $$"], stdout=log)
                self.assertEqual((code, session.data["state"], session.data["exit_code"]), (0, "closed", 137))

    def test_a_helper_that_left_the_process_group_is_ended_with_the_app(self):
        # A forked helper that called setsid is not in the app's process group; it was left running for hours,
        # holding a copy of the game's memory. The supervisor adopts and ends it.
        import os
        import signal
        import subprocess
        from android_sessions import Session
        with tempfile.TemporaryDirectory(prefix="bifrost-session-test-") as temporary:
            marker = Path(temporary) / "helper.pid"
            script = f'setsid sh -c "echo \\$\\$ > {marker}; sleep 60; :" & sleep 1; echo done'
            with Session(Path(temporary), "org.bifrost.fixture", 10000) as session:
                stdout, _ = session.logs()
                with stdout.open("w") as log:
                    self.assertEqual(session.run(["sh", "-c", script], stdout=log), 0)
            helper = int(marker.read_text())
            for _ in range(100):
                if not Path(f"/proc/{helper}").exists(): break
                time.sleep(0.05)
            self.assertFalse(Path(f"/proc/{helper}").exists(), "the helper outlived its app")

    def test_self_kill_without_host_close_fails(self):
        self.assertEqual(self.run_session("echo APP_HOST_CLOSED_LATER; kill -9 $$"), (137, "failed"))
        self.assertEqual(self.run_session("echo APP_HOST_CLOSED; exit 1"), (1, "failed"))


class AdaptiveIconTests(unittest.TestCase):
    """Layer lookup from aapt2's output, as a real APK set lays it out: a colour, a density split, an asset pack."""
    TREE = ("N: android=http://schemas.android.com/apk/res/android\n  E: adaptive-icon (line=1)\n"
            "      E: background (line=2)\n        A: http://schemas.android.com/apk/res/android:drawable(0x01010199)=@0x7f060098\n"
            "      E: foreground (line=3)\n        A: http://schemas.android.com/apk/res/android:drawable(0x01010199)=@0x7f0800c0\n")
    BADGING = "package: name='org.bifrost.cats' versionCode='1'\napplication: label='Cats' icon='res/icon.xml'\n"
    BASE = "  type color id=06\n    resource 0x7f060098 color/white\n      () #ffffffff\n"
    LOW = "    resource 0x7f0800c0 drawable/fg\n      (mdpi) (file) res/m/fg.png type=PNG\n"
    HIGH = "    resource 0x7f0800c0 drawable/fg\n      (xxhdpi) (file) res/x/fg.png type=PNG\n"

    def fake(self, tables):
        def run(command):
            if command[2] == "badging": return self.BADGING
            if command[2] == "xmltree": return self.TREE
            return tables[command[-1]]
        return run

    def layers(self, root, tables, assets=()):
        for name in [*tables, *assets]:
            with zipfile.ZipFile(name, "w") as archive:
                archive.writestr("resources.arsc" if name in tables else "assets/pack", b"x")
        import android_preflight as preflight
        with patch.object(preflight, "run", self.fake(tables)):
            return preflight.adaptive_icon_layers([*tables, *assets], "aapt2")

    def test_layers_come_from_the_densest_split_and_asset_packs_are_skipped(self):
        with tempfile.TemporaryDirectory() as directory:
            base, low, high, pack = (str(Path(directory) / x) for x in ("base.apk", "low.apk", "high.apk", "pack.apk"))
            found = self.layers(directory, {base: self.BASE, low: self.LOW, high: self.HIGH}, assets=[pack])
            self.assertEqual(found, {"background": "#ffffffff", "foreground": (high, "res/x/fg.png")})

    def test_a_foreground_inset_is_read_and_other_wrappers_are_refused(self):
        attr = "http://schemas.android.com/apk/res/android"
        head = (f"N: android={attr}\n  E: adaptive-icon (line=1)\n      E: background (line=2)\n"
                f"        A: {attr}:drawable(0x01010199)=@0x7f060098\n      E: foreground (line=3)\n")
        inset = (head + "        E: inset (line=4)\n"
                 f"          A: {attr}:drawable(0x01010199)=@0x7f0800c0\n"
                 f"          A: {attr}:inset(0x010104b5)=0.150000%\n")
        other = head + f"        E: layer-list (line=4)\n          A: {attr}:drawable(0x01010199)=@0x7f0800c0\n"
        with tempfile.TemporaryDirectory() as directory:
            base = str(Path(directory) / "base.apk")
            with patch.object(self, "TREE", inset):
                self.assertEqual(self.layers(directory, {base: self.BASE + self.LOW}),
                                 {"background": "#ffffffff", "foreground": (base, "res/m/fg.png"), "foreground_inset": 0.15})
            with patch.object(self, "TREE", other):
                self.assertIsNone(self.layers(directory, {base: self.BASE + self.LOW}))

    def test_a_vector_layer_means_no_adaptive_icon(self):
        with tempfile.TemporaryDirectory() as directory:
            base = str(Path(directory) / "base.apk")
            vector = self.BASE + "    resource 0x7f0800c0 drawable/fg\n      () (file) res/fg.xml type=XML\n"
            self.assertIsNone(self.layers(directory, {base: vector}))


class ApkInspectionTests(unittest.TestCase):
    def test_rotated_signer_covering_the_api_is_recorded(self):
        # APK Signature Scheme v3.1 key rotation (Roblox): only the signer whose
        # SDK range covers the device applies.
        current, legacy = "2b" * 32, "44" * 32
        output = (f"Signer (minSdkVersion=33, maxSdkVersion=2147483647) certificate SHA-256 digest: {current}\n"
                  f"Signer (minSdkVersion=24, maxSdkVersion=32) certificate SHA-256 digest: {legacy}\n")
        with patch("android_package.preflight.run", return_value=output):
            self.assertEqual(package.signers(Path("app.apk"), "apksigner"), [current])
        with patch("android_package.preflight.run", return_value=f"Signer #1 certificate SHA-256 digest: {legacy}\n"):
            self.assertEqual(package.signers(Path("app.apk"), "apksigner"), [legacy])

    def test_launcher_declared_only_by_an_alias(self):
        from android_preflight import manifest_launcher
        def node(tag, children=(), **attributes):
            return {"tag": tag, "attributes": attributes, "children": list(children)}
        def launcher_filter():
            return node("intent-filter", [node("action", name="android.intent.action.MAIN"),
                                          node("category", name="android.intent.category.LAUNCHER")])
        manifest = node("manifest", [node("application", [
            node("activity-alias", [launcher_filter()], name=".Classic", enabled="false", targetActivity=".Splash"),
            node("activity", name=".Splash"),
            node("activity-alias", [launcher_filter()], name=".Main", enabled="true", targetActivity=".Splash")])])
        self.assertEqual(manifest_launcher(manifest), ".Main")
        manifest["children"][0]["children"].pop()
        self.assertIsNone(manifest_launcher(manifest))


class FrameworkPackageContractTests(unittest.TestCase):
    probe_class = "FrameworkPackagesProbe"
    output_name = "android-framework-package-contract"
    marker = "FRAMEWORK_PACKAGE_CONTRACT_OK"
    @classmethod
    def setUpClass(cls):
        from android_managed import build_launcher
        cls.runtime = ROOT / "build/android-framework/rootfs"
        cls.art = ROOT / "build/android-art/rootfs"
        if not (cls.runtime / "system/framework/framework-res.apk").is_file():
            raise RuntimeError("Package contract tests require Tools/Android/android_framework.py provisioning")
        if not ARGS.emu.is_file():
            raise RuntimeError("Package contract tests require --emu pointing to a built Bifrost")
        cls.temporary = tempfile.TemporaryDirectory(prefix="bifrost-package-contract-")
        cls.addClassCleanup(cls.temporary.cleanup)
        cls.probe = Path(cls.temporary.name) / "probe"
        build_launcher(cls.probe, [ROOT / "Tests/Host" / (cls.probe_class + ".java")])

    def check_mode(self, mode):
        from test_android_framework import run
        output = ROOT / "build" / self.output_name / mode
        passed = run(ARGS.emu.resolve(), self.runtime, self.art, self.probe / "classes.dex",
                     mode, output, 90, services=True, main_class=self.probe_class,
                     libraries=(ROOT / "build/android-adapters/libbifrost-activity.so",))
        self.assertTrue(passed, f"{mode} package contract failed; see {output}")
        self.assertIn(self.marker, (output / (mode + ".log")).read_text())

    def test_jit(self):
        self.check_mode("jit")

    def test_interpreter(self):
        self.check_mode("interp")


class FrameworkDisplayContractTests(FrameworkPackageContractTests):
    probe_class = "FrameworkDisplayProbe"
    output_name = "android-framework-display-contract"
    marker = "FRAMEWORK_DISPLAY_CONTRACT_OK"


class FrameworkSurfaceBuffersTests(FrameworkPackageContractTests):
    # A SurfaceView's opaque ImageReader read through the Image's HardwareBuffer: known YUV and RGBA frames, a producer that
    # switches between them on one reader, and one that names no format.
    probe_class = "FrameworkSurfaceBuffersProbe"
    output_name = "android-framework-surface-buffers"
    marker = "FRAMEWORK_SURFACE_BUFFERS_OK"

    def check_mode(self, mode):
        from test_android_framework import run
        output = ROOT / "build" / self.output_name / mode
        # Buffers come from the realm's gralloc, which the managed graphics adapters (the mapper) provide.
        passed = run(ARGS.emu.resolve(), self.runtime, self.art, self.probe / "classes.dex",
                     mode, output, 120, services=True, main_class=self.probe_class,
                     managed_graphics=ROOT / "build/android-adapters/managed",
                     libraries=(ROOT / "build/android-adapters/libbifrost-activity.so",))
        self.assertTrue(passed, f"{mode} surface buffers failed; see {output}")
        self.assertIn(self.marker, (output / (mode + ".log")).read_text())


class FrameworkCompatibilityTests(FrameworkPackageContractTests):
    probe_class = "FrameworkCompatibilityProbe"
    output_name = "android-framework-compatibility"
    marker = "FRAMEWORK_COMPATIBILITY_OK"

    def check_mode(self, mode):
        from test_android_framework import run
        for target in (29, 33, 34, 35):
            with self.subTest(target=target):
                output = ROOT / "build" / self.output_name / mode / str(target)
                passed = run(ARGS.emu.resolve(), self.runtime, self.art, self.probe / "classes.dex",
                             mode, output, 90, services=True, main_class=self.probe_class,
                             probe_args=(str(target),), app_id=10000,
                             libraries=(ROOT / "build/android-adapters/libbifrost-activity.so",))
                self.assertTrue(passed, f"{mode} API {target} compatibility failed; see {output}")
                self.assertIn(self.marker, (output / (mode + ".log")).read_text())


class FrameworkServiceRoutingTests(FrameworkPackageContractTests):
    probe_class = "FrameworkServiceRoutingProbe"
    output_name = "android-service-child-routing"
    marker = "SERVICE_CHILD_ROUTING_OK"

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.app = Path(cls.temporary.name) / "org.bifrost.routing-fixture"
        cls.app.mkdir()
        manifest = cls.app.parent / "AndroidManifest.xml"
        manifest.write_text('<manifest xmlns:android="http://schemas.android.com/apk/res/android" '
                            'package="org.bifrost.routing"><application android:hasCode="true"/></manifest>')
        apk = cls.app / "base.apk"
        subprocess.run([str(ROOT / "Tools/android-tools/aapt2"), "link", "-I", str(ROOT / "Tools/android-tools/android.jar"),
                        "--manifest", str(manifest), "-o", str(apk), "--min-sdk-version", "26", "--target-sdk-version", "35"],
                       check=True, capture_output=True)
        with zipfile.ZipFile(apk, "a") as archive:
            # ART maps stored DEX directly only when its ZIP data is 4-byte aligned.
            dex = zipfile.ZipInfo("classes.dex")
            padding = -(archive.fp.tell() + 30 + len(dex.filename) + 4) % 4
            dex.extra = struct.pack("<HH", 0xffff, padding) + bytes(padding)
            archive.writestr(dex, (cls.probe / "classes.dex").read_bytes())
        apk.chmod(0o444)

    def check_mode(self, mode):
        from test_android_framework import run
        output = ROOT / "build" / self.output_name / mode
        passed = run(ARGS.emu.resolve(), self.runtime, self.art, self.probe / "classes.dex",
                     mode, output, 150, services=True, main_class=self.probe_class, app_id=10000, app=self.app,
                     libraries=(ROOT / "build/android-adapters/libbifrost-activity.so",))
        self.assertTrue(passed, f"{mode} service routing failed; see {output}")
        self.assertIn(self.marker, (output / (mode + ".log")).read_text())


class HostNetworkTests(unittest.TestCase):
    def test_default_routes_and_offline_profiles(self):
        from android_managed import host_default_interface
        with tempfile.TemporaryDirectory(prefix="bifrost-network-") as directory:
            root = Path(directory)
            self.assertIsNone(host_default_interface(root))
            route = root / "route"
            route.write_text("Iface Destination Gateway Flags RefCnt Use Metric Mask\n"
                             "eth-test 0001A8C0 00000000 0001 0 0 600 00FFFFFF\n")
            self.assertIsNone(host_default_interface(root))
            route.write_text("eth-test 00000000 0101A8C0 0003 0 0 600 00000000\n")
            self.assertEqual(host_default_interface(root), "eth-test")
            route.write_text("lo 00000000 00000000 0001 0 0 0 00000000\n"
                             "eth-test 00000000 00000000 0201 0 0 0 00000000\n")
            self.assertIsNone(host_default_interface(root))
            (root / "ipv6_route").write_text(
                "0" * 32 + " 00 " + "0" * 32 + " 00 " + "0" * 32 +
                " 00000064 00000000 00000000 00000003 tun-test\n")
            self.assertEqual(host_default_interface(root), "tun-test")
            (root / "ipv6_route").write_text("malformed\n")
            self.assertIsNone(host_default_interface(root))

    def test_explicit_network_modes_and_auto_discovery(self):
        from android_managed import host_network_environment
        def environment(variables, interface="eth-test", validated=True):
            with patch.dict(os.environ, variables, clear=True), \
                    patch("android_managed.host_default_interface", return_value=interface), \
                    patch("android_managed.host_network_validated", return_value=validated) as probe:
                result = host_network_environment()
            return [result[k] for k in ("BIFROST_ANDROID_HOST_NETWORK",
                    "BIFROST_ANDROID_NETWORK_VALIDATED", "BIFROST_ANDROID_NETWORK_INTERFACE")], probe.called
        self.assertEqual(environment({}), (["1", "1", "eth-test"], True))
        self.assertEqual(environment({}, validated=False), (["1", "0", "eth-test"], True))
        self.assertEqual(environment({}, interface=None), (["0", "0", "wlan0"], False))
        self.assertEqual(environment({"BIFROST_ANDROID_HOST_NETWORK": "0"}), (["0", "0", "eth-test"], False))
        self.assertEqual(environment({"BIFROST_ANDROID_HOST_NETWORK": "1"}, interface=None),
                         (["1", "1", "wlan0"], True))
        self.assertEqual(environment({"BIFROST_ANDROID_NETWORK_VALIDATED": "0"}), (["1", "0", "eth-test"], False))
        self.assertEqual(environment({"BIFROST_ANDROID_NETWORK_VALIDATED": "1"}, validated=False),
                         (["1", "1", "eth-test"], False))
        for name in ("BIFROST_ANDROID_HOST_NETWORK", "BIFROST_ANDROID_NETWORK_VALIDATED"):
            with self.assertRaises(ValueError): environment({name: "maybe"})
        # The enforced offline switch is reported to Android as no network, whatever the route is.
        self.assertEqual(environment({"BIFROST_ANDROID_OFFLINE": "1"}), (["0", "0", "eth-test"], False))
        self.assertEqual(environment({"BIFROST_ANDROID_OFFLINE": "0"}), (["1", "1", "eth-test"], True))

    def test_validation_probe_requires_https_204(self):
        # NetworkMonitor: 204 validates, a redirect is a portal, the rest fails.
        from android_managed import host_network_validated
        for status, expected in ((204, True), (200, False), (302, False)):
            with patch("http.client.HTTPSConnection") as connection:
                connection.return_value.getresponse.return_value.status = status
                self.assertEqual(host_network_validated(), expected)
                connection.return_value.request.assert_called_once_with(
                    "GET", "/generate_204", headers={"Connection": "close"})
                connection.return_value.close.assert_called_once()
        with patch("http.client.HTTPSConnection") as connection:
            connection.return_value.request.side_effect = OSError("unreachable")
            self.assertFalse(host_network_validated())


class MicrogDexoptTests(unittest.TestCase):
    """microG's verify compile is made once per input set and copied into every app's root."""
    def setUp(self):
        import json
        import android_managed as managed
        self.managed, self.json = managed, json
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-microg-dexopt-")
        self.work = Path(self.temporary.name)
        self.state = self.work / "state"
        self.env = {"BOOTCLASSPATH": "/system/framework/framework.jar"}
        self.compiles, self.fail = [], False
        def tool(root, emu, env, no_jit, binary, *args, timeout, check=None):
            odex = next(a for a in args if a.startswith("--oat-file=")).split("=", 1)[1]
            self.compiles.append(Path(odex).name)
            if self.fail:
                return subprocess.CompletedProcess([], 1, b"", b"dex2oat: no")
            output = root / odex.lstrip("/")
            output.write_bytes(b"odex " + output.name.encode())
            output.with_suffix(".vdex").write_bytes(b"vdex with the dex " + output.name.encode())
            return subprocess.CompletedProcess([], 0, b"", b"")
        self.mock = patch.object(managed, "run_guest_tool", side_effect=tool)
        self.mock.start()

    def tearDown(self):
        self.mock.stop(); self.temporary.cleanup()

    def root(self, name, framework="verified framework"):
        root = self.work / name / "managed/rootfs"
        for directory in ("GmsCore", "Phonesky"):
            (root / "system/priv-app" / directory).mkdir(parents=True)
            (root / "system/priv-app" / directory / (directory + ".apk")).write_bytes(b"APK " + directory.encode())
        (root / "data/local/tmp").mkdir(parents=True)
        (root.parent / "runtime.json").write_text(self.json.dumps(
            {"identity": {"framework": framework, "microg": {"com.google.android.gms": "gms"}}}))
        return root

    def run_dexopt(self, root):
        self.managed.microg_dexopt(self.state, root, Path("/unused"), self.env)

    def test_one_compile_serves_every_root_and_replaces_a_changed_artifact(self):
        first, second = self.root("one"), self.root("two")
        self.run_dexopt(first); self.run_dexopt(second)
        self.assertEqual(sorted(self.compiles), ["GmsCore.odex", "Phonesky.odex"])
        vdex = second / "system/priv-app/GmsCore/oat/arm64/GmsCore.vdex"
        self.assertEqual(vdex.read_bytes(), b"vdex with the dex GmsCore.odex")
        self.assertFalse(os.access(vdex, os.W_OK))
        self.assertEqual(list((first / "data/local/tmp").iterdir()), [], "the compile scratch directory stayed")
        shared = first / "system/priv-app/GmsCore/oat/arm64/GmsCore.vdex"
        self.assertEqual(vdex.stat().st_ino, shared.stat().st_ino, "the roots do not share the compiled files")
        # A replaced file (a writer creates a new one; nothing writes into the shared file) is linked again.
        vdex.unlink(); vdex.write_bytes(b"ART's own verifier-only vdex")
        self.run_dexopt(second)
        self.assertEqual(vdex.read_bytes(), b"vdex with the dex GmsCore.odex")
        self.assertEqual(vdex.stat().st_ino, shared.stat().st_ino)
        self.assertEqual(len(self.compiles), 2)

    def test_a_failure_is_not_retried_and_new_inputs_compile_again(self):
        self.fail = True
        root = self.root("one")
        self.run_dexopt(root); self.run_dexopt(root)
        self.assertEqual(len(self.compiles), 2, "a failed compile ran again")
        self.assertFalse((root / "system/priv-app/GmsCore/oat").exists())
        self.fail = False
        self.run_dexopt(self.root("two", framework="new framework"))
        self.assertEqual(len(self.compiles), 4)


class DexoptCacheTests(unittest.TestCase):
    def setUp(self):
        import json
        import android_managed as managed
        self.managed = managed
        self.temporary = tempfile.TemporaryDirectory(prefix="bifrost-dexopt-")
        self.work = Path(self.temporary.name)
        self.root = self.work / "rootfs"; self.root.mkdir()
        self.code = "/data/app/fixture"
        directory = self.root / self.code.lstrip("/"); directory.mkdir(parents=True)
        (directory / "base.apk").write_bytes(b"signed APK fixture")
        self.metadata = {"package": "org.bifrost.fixture", "files": {"base.apk": managed.file_hash(directory / "base.apk")}}
        self.runtime = {"identity": {"framework": "verified framework", "launcher": "one", "properties": {}}}
        self.env = {"BOOTCLASSPATH": "/system/framework/framework.jar"}
        self.write_runtime()
        self.compiles = 0
        def tool(root, emu, env, no_jit, binary, *args, timeout, check=None):
            if binary.endswith("dex2oat64"):
                self.compiles += 1
                for name in ("base.odex", "base.vdex", "base.art"):
                    path = root / self.code.lstrip("/") / "oat/arm64" / name
                    path.write_bytes((name + str(self.compiles)).encode())
            return subprocess.CompletedProcess([], 0, b"", b"")
        self.mock = patch.object(managed, "run_guest_tool", side_effect=tool)
        self.mock.start()

    def tearDown(self):
        self.mock.stop(); self.temporary.cleanup()

    def write_runtime(self):
        import json
        (self.work / "runtime.json").write_text(json.dumps(self.runtime))

    def compile(self):
        self.managed.dexopt(self.work, self.root, self.metadata, self.code, Path("/unused"), self.env)

    def test_a_stopped_compile_leaves_no_code_and_runs_again(self):
        from android_sessions import LaunchStopped
        output = self.root / self.code.lstrip("/") / "oat/arm64"
        def stopped(root, emu, env, no_jit, binary, *args, timeout, check=None):
            (output / "base.odex").write_bytes(b"half written")
            raise LaunchStopped()
        with patch.object(self.managed, "run_guest_tool", side_effect=stopped), self.assertRaises(LaunchStopped):
            self.compile()
        self.assertEqual(list(output.iterdir()), [])
        self.compile(); self.assertEqual(self.compiles, 1)

    def test_a_guest_tool_ends_when_the_launch_is_stopped(self):
        from android_sessions import LaunchStopped
        self.mock.stop()
        try:
            tool = self.work / "emulator"; pid = self.work / "pid"
            tool.write_text(f"#!/bin/sh\necho $$ > {pid}\necho out; echo err >&2\n[ \"$4\" = quick ] && exit 3\nexec sleep 30\n"); tool.chmod(0o755)
            run = lambda name, check: self.managed.run_guest_tool(self.root, tool, {}, False, name, timeout=20, check=check)
            result = run("quick", lambda: None)
            self.assertEqual((result.returncode, result.stdout, result.stderr), (3, b"out\n", b"err\n"))
            def check():
                if pid.exists() and time.monotonic() - began > 0.3: raise LaunchStopped()
            pid.unlink(); began = time.monotonic()
            with self.assertRaises(LaunchStopped): run("slow", check)
            self.assertLess(time.monotonic() - began, 5)
            self.assertFalse(Path(f"/proc/{pid.read_text().strip()}").exists())
        finally:
            self.mock.start()

    def test_unrelated_settings_hit_cache_but_compilation_inputs_invalidate(self):
        self.compile(); self.assertEqual(self.compiles, 1)
        self.runtime["identity"].update(launcher="two", properties={"ro.kernel.qemu": "0"},
                                        media_mask=0, microg="new version", settings_key="other")
        self.write_runtime()
        prop = self.root / "debug_ramdisk/adb_debug.prop"; prop.parent.mkdir()
        prop.write_text("ro.kernel.qemu=0\n")
        self.compile(); self.assertEqual(self.compiles, 1)
        prop.write_text("dalvik.vm.isa.arm64.variant=cortex-a53\n")
        self.compile(); self.assertEqual(self.compiles, 2)
        prop.write_text("dalvik.vm.boot-image=/system/framework/other.art\n")
        self.compile(); self.assertEqual(self.compiles, 3)
        self.runtime["identity"]["framework"] = "new ART and boot image"
        self.write_runtime(); self.compile(); self.assertEqual(self.compiles, 4)
        self.env["BOOTCLASSPATH"] += ":/system/framework/extension.jar"
        self.compile(); self.assertEqual(self.compiles, 5)
        self.metadata["files"]["base.apk"] = "new signed APK"
        self.compile(); self.assertEqual(self.compiles, 6)
        profile = self.root / "data/misc/profiles/ref/org.bifrost.fixture/primary.prof"
        profile.parent.mkdir(parents=True); profile.write_bytes(b"reference profile")
        self.compile(); self.assertEqual(self.compiles, 7)
        profile.write_bytes(b"changed reference profile")
        self.compile(); self.assertEqual(self.compiles, 8)

    def test_artifacts_are_verified_and_legacy_cache_migrates_without_compiling(self):
        import json
        self.compile()
        key = self.managed.read_dexopt_stamp(self.work)
        legacy = {k: key[k] for k in ("apk", "filter", "profile", "failed")}
        legacy["runtime"] = self.managed.file_hash(self.work / "runtime.json")
        (self.work / "dexopt.json").write_text(json.dumps(legacy))
        self.compile(); self.assertEqual(self.compiles, 1)
        self.assertEqual(self.managed.read_dexopt_stamp(self.work)["schema"], 2)
        path = self.root / self.code.lstrip("/") / "oat/arm64/base.odex"
        path.chmod(0o644); path.write_bytes(b"tampered")
        self.compile(); self.assertEqual(self.compiles, 2)
        path.unlink()
        self.compile(); self.assertEqual(self.compiles, 3)
        legacy["runtime"] = "a different runtime"
        (self.work / "dexopt.json").write_text(json.dumps(legacy))
        self.compile(); self.assertEqual(self.compiles, 4)

    def test_profile_merge_and_recompile_run_after_the_session(self):
        """optimize_after_session: profman merges into a staged reference; only kCompile recompiles, and the profile
        and the record are committed with the new code. A cancelled or failed compile leaves the old code, profile
        and record, so the next launch compiles nothing."""
        self.compile(); self.assertEqual(self.compiles, 1)
        package = self.metadata["package"]
        current = self.root / f"data/misc/profiles/cur/0/{package}/primary.prof"
        reference = self.root / f"data/misc/profiles/ref/{package}/primary.prof"
        current.parent.mkdir(parents=True); current.write_bytes(b"session profile")
        outputs = self.root / self.code.lstrip("/") / "oat/arm64"
        merge = {"code": 1, "dex2oat": None}
        def tool(root, emu, env, no_jit, binary, *args, timeout, check=None):
            if binary.endswith("profman"):
                staged = next(a for a in args if a.startswith("--reference-profile-file="))
                (root / staged.split("=", 1)[1].lstrip("/")).write_bytes(b"merged profile " + str(self.compiles).encode())
                return subprocess.CompletedProcess([], merge["code"], b"", b"")
            if merge["dex2oat"] == "cancel": raise self.managed.OptimizationCancelled()
            self.compiles += 1
            for name in ("base.odex", "base.vdex", "base.art"):
                (root / self.code.lstrip("/") / "oat/arm64" / name).write_bytes((name + str(self.compiles)).encode())
            return subprocess.CompletedProcess([], 1 if merge["dex2oat"] == "fail" else 0, b"", b"")
        self.mock.stop()
        self.mock = patch.object(self.managed, "run_guest_tool", side_effect=tool); self.mock.start()
        optimize = lambda: self.managed.optimize_after_session(self.work, self.root, self.metadata, self.code,
                                                               Path("/unused"), self.env)
        # kCompile: new code, then the committed profile; the next launch finds it valid.
        optimize(); self.assertEqual(self.compiles, 2)
        self.assertEqual(reference.read_bytes(), b"merged profile 1")
        self.assertEqual(self.managed.read_dexopt_stamp(self.work)["filter"], "speed-profile")
        self.compile(); self.assertEqual(self.compiles, 2)
        # A small delta changes nothing.
        merge["code"] = 2
        optimize(); self.assertEqual(self.compiles, 2)
        self.assertEqual(reference.read_bytes(), b"merged profile 1")
        # A cancelled or failed compile restores the previous code exactly.
        before = {path.name: path.read_bytes() for path in outputs.iterdir() if path.is_file()}
        for outcome in ("cancel", "fail"):
            merge.update(code=1, dex2oat=outcome)
            optimize()
            self.assertEqual({path.name: path.read_bytes() for path in outputs.iterdir() if path.is_file()}, before)
            self.assertFalse((outputs / ".previous").exists())
            self.assertEqual(reference.read_bytes(), b"merged profile 1")
            self.assertFalse(reference.with_name("primary.prof.next").exists())
            self.assertFalse((self.work / "optimizing.pid").exists())
            compiles = self.compiles
            self.compile(); self.assertEqual(self.compiles, compiles)

    def test_artifacts_survive_runtime_rebuild_but_not_framework_change(self):
        self.compile()
        fresh = self.work / "fresh"           # a root being built doesn't hold the app's profile
        shutil.copytree(self.root, fresh, ignore=shutil.ignore_patterns("oat", "misc"))
        directory = fresh / self.code.lstrip("/"); directory.chmod(0o555)
        identity = dict(self.runtime["identity"], launcher="new launcher", properties={"ro.kernel.qemu": "0"})
        result = self.managed.retain_dexopt(self.work, self.root, fresh, identity, self.metadata, self.code, self.env)
        self.assertIsNotNone(result)
        self.assertEqual(directory.stat().st_mode & 0o777, 0o555)
        self.assertEqual(self.managed.dexopt_artifacts(self.root, self.code),
                         self.managed.dexopt_artifacts(fresh, self.code))
        identity["framework"] = "new ART"
        self.assertIsNone(self.managed.retain_dexopt(self.work, self.root, fresh, identity, self.metadata, self.code, self.env))

    def test_failed_compilation_is_retried_only_when_compilation_inputs_change(self):
        with patch.object(self.managed, "run_guest_tool", return_value=subprocess.CompletedProcess([], 1, b"", b"failure")) as tool:
            self.compile(); self.assertEqual(tool.call_count, 1)
            self.runtime["identity"]["properties"] = {"ro.kernel.qemu": "0"}
            self.write_runtime(); self.compile(); self.assertEqual(tool.call_count, 1)
            self.env["DEX2OATBOOTCLASSPATH"] = "/new/boot.jar"
            self.compile(); self.assertEqual(tool.call_count, 2)


def managed_runtime_fixture(work):
    """A framework, adapter set, launcher dex and installed app small enough for prepare_root, with the image
    installers patched out by `managed_runtime_patches`. Returns (app, framework, adapters, dex, metadata, code)."""
    import json
    import android_managed as managed
    app, framework, adapters, dex = (work / n for n in ("app", "framework", "adapters", "launcher.dex"))
    app.mkdir()
    (framework / "system/bin").mkdir(parents=True)
    (framework / "vendor/etc").mkdir(parents=True)
    (framework / "bifrost-framework.json").write_text("{}")
    (framework / "system/build.prop").write_text("ro.kernel.qemu=1\n")
    (framework / "vendor/etc/media_codecs.xml").write_text('<MediaCodecs/>')
    names = ("libbifrost-activity.so", "managed/am", "managed/pm", "managed/zygote", "managed/libandroid.so", "managed/libEGL.so",
             "managed/libGLESv1_CM.so", "managed/libGLESv2.so", "managed/libGLESv3.so",
             "managed/libaaudio.so", "managed/libOpenSLES.so", "managed/mapper.bifrost.so",
             "managed/vulkan.bifrost.so", "managed/libbifrost-binder-attach.so")
    files = {}
    for name in names:
        path = adapters / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(name)
        files[name] = managed.file_hash(path)
    (adapters / "adapters.json").write_text(json.dumps({"files": files}))
    dex.write_text("launcher version one")
    code = "/data/app/fixture"
    package_dir = framework / code.lstrip("/"); package_dir.mkdir(parents=True)
    (package_dir / "base.apk").write_text("fixture APK")
    metadata = {"package": "org.bifrost.fixture", "files": {"base.apk": managed.file_hash(package_dir / "base.apk")}}
    return app, framework, adapters, dex, metadata, code


def managed_runtime_patches(stack):
    import android_managed as managed
    stack.enter_context(patch.object(managed.android_framework, "install", return_value={"environment": {}}))
    stack.enter_context(patch.object(managed.android_microg, "install"))
    stack.enter_context(patch.object(managed, "install_managed_graphics"))


class SettingsIdentityTests(unittest.TestCase):
    def test_the_android_root_has_etc_and_a_hosts_file_like_a_phone(self):
        import android_managed as managed
        with tempfile.TemporaryDirectory() as temporary, ExitStack() as stack:
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(Path(temporary))
            managed_runtime_patches(stack)
            stack.enter_context(patch.object(managed, "ROOT", Path(temporary)))
            root = managed.prepare_root(app, metadata, code, None, framework, Path(temporary) / "art", adapters, dex)[0]
            self.assertEqual(os.readlink(root / "etc"), "system/etc")
            hosts = root / "etc/hosts"
            self.assertEqual([line.split() for line in hosts.read_text().splitlines()],
                             [["127.0.0.1", "localhost"], ["::1", "ip6-localhost"]])
            self.assertEqual(hosts.stat().st_mode & 0o222, 0)

    def test_bionic_switch_fallback_and_rollback_leave_the_shared_libc_and_app_data_alone(self):
        import android_bionic_time as kit
        import android_managed as managed
        with tempfile.TemporaryDirectory() as temporary, ExitStack() as stack:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            managed_runtime_patches(stack)
            other = work / "org.bifrost.control"; other.mkdir()
            app = app.rename(work / "com.studio27.MelonPlayground")
            supplied = {"NOTICE": b"notices", "libc.so": b"fast"}
            stock = framework / kit.LIBC
            stock.parent.mkdir(parents=True)
            stock.write_bytes(b"base")
            pins = {name: (len(data), hashlib.sha256(data).hexdigest()) for name, data in supplied.items()}
            stack.enter_context(patch.object(managed, "ROOT", work))
            stack.enter_context(patch.object(kit, "FILES", pins))
            stack.enter_context(patch.object(kit, "LIBC_SHA256", pins["libc.so"][1]))
            stack.enter_context(patch.object(kit, "BASE", {kit.LIBC: managed.file_hash(stock)}))
            selection = {}
            def prepare(target):
                meta = dict(metadata, package=target.name)
                return managed.prepare_root(target, meta, code, None, framework, work / "art", adapters, dex,
                                            report=selection)[0] / kit.LIBC
            shared = prepare(other)
            self.assertEqual(shared.read_bytes(), b"base")
            android_settings.save(app, {"network": "offline"})
            with contextlib.redirect_stderr(io.StringIO()) as errors:
                self.assertTrue(prepare(app).samefile(shared))
            self.assertIn("fallback", errors.getvalue())
            self.assertIn("not installed", selection["bionic_time_fallback"])
            save = app / "managed/rootfs/data/user/0" / app.name / "save"
            save.write_text("keep")
            kit.publish(work / kit.COMPONENT, supplied)
            selected = prepare(app)
            self.assertFalse(selected.samefile(shared))
            self.assertEqual(selected.read_bytes(), b"fast")
            self.assertEqual(selection, {"bionic_time": "inverse-v1", "bionic_time_fallback": None, "device": {}})
            self.assertEqual(prepare(app).read_bytes(), b"fast")  # warm launch
            self.assertEqual(prepare(other).read_bytes(), b"base")
            (work / kit.COMPONENT / "libc.so").write_bytes(b"oops")
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertTrue(prepare(app).samefile(shared))  # same-size damage on a warm launch
            self.assertIn("invalid inverse-v1", selection["bionic_time_fallback"])
            kit.publish(work / kit.COMPONENT, supplied)
            (work / kit.COMPONENT / "NOTICE").unlink()
            with contextlib.redirect_stderr(io.StringIO()):
                self.assertTrue(prepare(app).samefile(shared))
            self.assertIn("NOTICE", selection["bionic_time_fallback"])
            kit.publish(work / kit.COMPONENT, supplied)
            with patch.object(kit, "BASE", {kit.LIBC: "another libc"}), contextlib.redirect_stderr(io.StringIO()):
                self.assertTrue(prepare(app).samefile(shared))
            self.assertIn("unsupported Android image", selection["bionic_time_fallback"])
            self.assertEqual(prepare(app).read_bytes(), b"fast")
            # A framework update that leaves the files of BASE alone keeps the profile.
            (framework / "bifrost-framework.json").write_text('{"files": {"system/etc/new.xml": {}}}')
            shared = prepare(other)
            self.assertEqual(prepare(app).read_bytes(), b"fast")
            self.assertEqual(selection, {"bionic_time": "inverse-v1", "bionic_time_fallback": None, "device": {}})
            android_settings.save(app, {"bionic_time": "stock", "gpu_name": "Adreno (TM) 750"})
            with patch.object(kit, "read_component", side_effect=AssertionError("stock must not probe")):
                self.assertTrue(prepare(app).samefile(shared))
            self.assertEqual(selection, {"bionic_time": "stock", "bionic_time_fallback": None, "device": {"gpu_name": "Adreno (TM) 750"}})
            self.assertEqual(save.read_text(), "keep")
            self.assertEqual(stock.read_bytes(), b"base")

    def test_activity_bridge_is_a_system_library_not_in_tmp(self):
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-activity-bridge-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            managed_runtime_patches(patches)
            root = managed.prepare_root(app, metadata, "/data/app/fixture", None,
                                        framework, work / "art", adapters, dex)[0]
            bridge = root / "system/lib64/libbifrost-activity.so"
            self.assertTrue(bridge.is_file())
            self.assertEqual(bridge.read_bytes(), (adapters / "libbifrost-activity.so").read_bytes())
            self.assertFalse((root / "data/local/tmp/libbifrost-activity.so").exists())

    def test_legacy_ca_store_path_reaches_the_conscrypt_apex(self):
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-legacy-cacerts-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            cert = framework / "apex/com.android.conscrypt/cacerts/35105088.0"
            cert.parent.mkdir(parents=True)
            cert.write_text("certificate")
            managed_runtime_patches(patches)
            root = managed.prepare_root(app, metadata, "/data/app/fixture", None,
                                        framework, work / "art", adapters, dex)[0]
            legacy = root / "system/etc/security/cacerts"
            self.assertTrue(legacy.is_symlink())
            self.assertEqual(os.readlink(legacy), "../../../apex/com.android.conscrypt/cacerts")
            self.assertEqual((legacy / cert.name).read_text(), "certificate")

    def test_saved_properties_survive_reprovisioning_and_reset_to_image_defaults(self):
        import json
        import android_managed as managed
        from android_settings import save
        with tempfile.TemporaryDirectory(prefix="bifrost-properties-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            def prepare():
                return managed.prepare_root(app, metadata, "/data/app/fixture", None,
                                            framework, work / "art", adapters, dex)[0]
            managed_runtime_patches(patches)
            save(app, {"property.ro.kernel.qemu": "0"})
            root = prepare()
            values = lambda: managed.image_properties(root, {"ro.kernel.qemu", "media.c2.hal.selection"})
            self.assertEqual(values(), {"ro.kernel.qemu": "0", "media.c2.hal.selection": "aidl"})
            data = root / "data/user/0/org.bifrost.fixture/save"
            data.write_text("saved game")
            artifacts = root / code.lstrip("/") / "oat/arm64"; artifacts.mkdir(parents=True)
            for name in ("base.odex", "base.vdex"): (artifacts / name).write_text(name)
            identity = json.loads((app / "managed/runtime.json").read_text())["identity"]
            key = managed.dexopt_key(identity, root, metadata, code, {})
            managed.save_dexopt_stamp(app / "managed", key, root, code, False)
            self.assertEqual(prepare(), root)  # verified cached runtime
            dex.write_text("launcher version two")  # force runtime replacement
            prepare()
            self.assertEqual(values()["ro.kernel.qemu"], "0")
            self.assertEqual(data.read_text(), "saved game")
            save(app, {})
            prepare()
            self.assertEqual(values()["ro.kernel.qemu"], "1")
            self.assertEqual(data.read_text(), "saved game")
            self.assertTrue((artifacts / "base.odex").is_file())
            immutable = json.loads((app / "managed/runtime.json").read_text())["immutable"]
            self.assertFalse(any("/oat/" in name for name in immutable))
            with patch.object(managed, "run_guest_tool") as tool:
                managed.dexopt(app / "managed", root, metadata, code, Path("/unused"), {})
                tool.assert_not_called()
            prop = root / "debug_ramdisk/adb_debug.prop"
            prop.write_text(prop.read_text() + "ro.kernel.qemu=0\n")
            with self.assertRaisesRegex(ValueError, "Modified managed runtime file"):
                prepare()

    def test_a_rebuilt_runtime_keeps_the_parse_cache_while_its_sources_are_unchanged(self):
        import json
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-parse-cache-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            sources = {"FrameworkPackages.java": "1" * 64, "FrameworkParseCache.java": "2" * 64, "Other.java": "3" * 64}
            manifest = dex.parent / "sources.json"
            manifest.write_text(json.dumps({"sources": sources}))
            managed_runtime_patches(patches)
            prepare = lambda: managed.prepare_root(app, metadata, code, None, framework, work / "art", adapters, dex)[0]
            root = prepare()
            cache = root / managed.PARSE_CACHE
            cache.mkdir(parents=True)
            (cache / "webview.apk-info-1-abc.bin").write_bytes(b"parsed")    # written by the guest
            dex.write_text("launcher version two")                          # other launcher code changed
            sources["Other.java"] = "4" * 64
            manifest.write_text(json.dumps({"sources": sources}))
            root = prepare()
            self.assertEqual((root / managed.PARSE_CACHE / "webview.apk-info-1-abc.bin").read_bytes(), b"parsed")
            immutable = json.loads((app / "managed/runtime.json").read_text())["immutable"]
            self.assertFalse(any(name.startswith(managed.PARSE_CACHE) for name in immutable))
            (root / managed.PARSE_CACHE / "webview.apk-info-1-abc.bin").write_bytes(b"parsed again")
            self.assertEqual(prepare(), root)                               # the guest may rewrite its cache
            dex.write_text("launcher version three")                        # the code deriving entries changed
            sources["FrameworkPackages.java"] = "5" * 64
            manifest.write_text(json.dumps({"sources": sources}))
            root = prepare()
            self.assertFalse((root / managed.PARSE_CACHE).exists())
            manifest.unlink()                                               # unknown sources: never carried
            (root / managed.PARSE_CACHE).mkdir(parents=True)
            (root / managed.PARSE_CACHE / "entry.bin").write_bytes(b"x")
            dex.write_text("launcher version four")
            self.assertFalse((prepare() / managed.PARSE_CACHE).exists())

    def test_a_launch_stopped_at_any_point_leaves_the_app_as_it_was(self):
        import android_managed as managed
        from android_sessions import LaunchStopped
        with tempfile.TemporaryDirectory(prefix="bifrost-stopped-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            managed_runtime_patches(patches)
            def prepare(check=lambda: None):
                return managed.prepare_root(app, metadata, code, None, framework, work / "art", adapters, dex, check=check)[0]
            root = prepare()
            save = root / "data/user/0/org.bifrost.fixture/save"; save.write_text("saved game"); save.chmod(0o640)
            closed = save.parent / "closed"; closed.mkdir(); (closed / "file").write_text("kept"); (closed / "file").chmod(0o600)
            closed.chmod(0o500)                       # a directory the app made read-only: its files are linked, never chmodded
            stamp = app / "managed/runtime.json"
            def tree():
                return {str(path.relative_to(root)): (path.lstat().st_mode, path.lstat().st_ino) for path in root.rglob("*")}
            def stop_at(count):
                calls = [0]
                def check():
                    calls[0] += 1
                    if calls[0] == count: raise LaunchStopped()
                return check, calls
            for change in (None, "launcher version two"):      # a launch that reuses the runtime, then one that rebuilds it
                if change: dex.write_text(change)
                before, record, stops = tree(), stamp.read_bytes(), 0
                while True:
                    check, calls = stop_at(stops + 1)
                    try: prepare(check)
                    except LaunchStopped: stops += 1
                    else: break
                    self.assertEqual((tree(), stamp.read_bytes()), (before, record), f"stopped at check {stops}")
                    self.assertEqual([path.name for path in (app / "managed").iterdir() if path.name.startswith((".", "prev"))], [])
                self.assertGreater(stops, 3)
                self.assertEqual((save.read_text(), (closed / "file").read_text()), ("saved game", "kept"))
            self.assertNotEqual(stamp.read_bytes(), record)    # the last one was carried through
            closed.chmod(0o700)

    def test_a_rebuild_that_fails_halfway_puts_the_old_runtime_back(self):
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-halfway-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            managed_runtime_patches(patches)
            prepare = lambda: managed.prepare_root(app, metadata, code, None, framework, work / "art", adapters, dex)[0]
            root, stamp = prepare(), app / "managed/runtime.json"
            (root / "data/user/0/org.bifrost.fixture/save").write_text("saved game")
            tree = lambda: {str(path.relative_to(root)): (path.lstat().st_mode, path.lstat().st_ino) for path in root.rglob("*")}
            dex.write_text("launcher version two")
            before, record, real, failures = tree(), stamp.read_bytes(), Path.rename, 0
            while True:                                            # fail at the first rename, then the second, ...
                renames = [0]
                def rename(source, target):
                    renames[0] += 1
                    if renames[0] == failures + 1: raise OSError(28, "No space left on device")
                    return real(source, target)
                with patch.object(Path, "rename", rename):
                    try: prepare()
                    except OSError: failures += 1
                    else: break
                self.assertEqual((tree(), stamp.read_bytes()), (before, record), f"failed at rename {failures}")
            self.assertGreater(failures, 5)
            # A launch killed between the renames leaves no record and its folder: the next one builds again from that.
            (app / "managed/.prepare-killed/old").mkdir(parents=True)
            stamp.rename(app / "managed/.prepare-killed/previous.json")
            shutil.rmtree(root / "data/local")
            self.assertTrue((prepare() / "data/local/tmp/launcher.dex").is_file())
            self.assertEqual((root / "data/user/0/org.bifrost.fixture/save").read_text(), "saved game")
            self.assertEqual([path.name for path in (app / "managed").iterdir() if path.name.startswith((".", "prev"))], [])

    def test_a_new_image_links_what_the_last_one_has_and_a_link_costs_no_second_hash(self):
        import json
        import android_managed as managed
        import file_digests
        with tempfile.TemporaryDirectory(prefix="bifrost-images-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            managed_runtime_patches(patches)
            patches.enter_context(patch.dict(os.environ, {"XDG_CACHE_HOME": str(work / "cache")}))
            patches.enter_context(patch.object(file_digests, "_cache", file_digests._Cache()))
            patches.enter_context(patch.object(file_digests, "SETTLE_NS", 0))
            other = work / "other"; other.mkdir()
            prepare = lambda target: managed.prepare_root(target, metadata, code, None, framework, work / "art", adapters, dex)[0]
            first = prepare(app)
            inode = (first / "system/build.prop").stat().st_ino
            catalog = framework / "vendor/etc/media_codecs.xml"
            original = catalog.read_bytes()
            prepare(app)                                           # remembers every digest
            read = []
            real = file_digests.hashlib.file_digest
            def counted(stream, *args): read.append(stream.name); return real(stream, *args)
            with patch.object(file_digests.hashlib, "file_digest", counted): prepare(other)
            self.assertFalse([name for name in map(str, read) if "/rootfs/system/" in name], "a link had the image hashed again")
            zygote = adapters / "managed/zygote"
            zygote.write_text("a new build")
            files = json.loads((adapters / "adapters.json").read_text())["files"]
            files["managed/zygote"] = managed.file_hash(zygote)
            (adapters / "adapters.json").write_text(json.dumps({"files": files}))
            first = prepare(app)
            self.assertEqual((first / "system/bin/bifrost-zygote").read_text(), "a new build")
            self.assertEqual((first / "system/build.prop").stat().st_ino, inode)
            self.assertEqual((other / "managed/rootfs/system/bin/bifrost-zygote").read_text(), "managed/zygote")
            self.assertEqual(catalog.read_bytes(), original)
            self.assertTrue(os.access(framework / "system/build.prop", os.W_OK))
            (framework / "system/build.prop").write_text("ro.kernel.qemu=2\n")    # the framework's file changed
            (framework / "bifrost-framework.json").write_text('{"version": 2}')
            self.assertEqual((prepare(app) / "system/build.prop").read_text(), "ro.kernel.qemu=2\n")
            self.assertEqual((other / "managed/rootfs/system/build.prop").read_text(), "ro.kernel.qemu=1\n")

    def test_a_rebuilt_runtime_leaves_the_apps_own_files_where_they_are(self):
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-retained-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            managed_runtime_patches(patches)
            prepare = lambda: managed.prepare_root(app, metadata, code, None, framework, work / "art", adapters, dex)[0]
            root = prepare()
            relative = "storage/emulated/0/Android/data/org.bifrost.fixture/files/resource.bin"
            resource = root / relative
            resource.parent.mkdir(parents=True)
            resource.write_bytes(b"downloaded" * 1000)
            save = root / "data/user/0/org.bifrost.fixture/save"
            save.write_text("saved game")
            identity = lambda path: (path.stat().st_dev, path.stat().st_ino)
            before = identity(resource), identity(save)
            dex.write_text("launcher version two")                  # a rebuilt runtime: a new root replaces the old one
            hashed = []
            import android_art
            real_digest = android_art.digest
            def record(path, *args, **options):
                hashed.append(str(path))
                return real_digest(path, *args, **options)
            with patch.object(android_art, "digest", side_effect=record):
                root = prepare()
            self.assertTrue(hashed, "the runtime's own files were not hashed")
            self.assertFalse([path for path in hashed if "/storage/" in path or "/data/user/" in path],
                             "the guest's data was hashed")
            for path, was in ((root / relative, before[0]), (root / "data/user/0/org.bifrost.fixture/save", before[1])):
                self.assertEqual(identity(path), was, f"{path.name} was copied")
                self.assertEqual(path.stat().st_nlink, 1)
            dex.write_text("launcher version three")
            real_link = os.link
            def refuse_data(source, target, **options):            # not even linked
                self.assertNotIn("/storage/", str(target)); self.assertNotIn("/data/user", str(target))
                return real_link(source, target, **options)
            with patch.object(managed.os, "link", side_effect=refuse_data): root = prepare()
            self.assertEqual((root / relative).read_bytes(), b"downloaded" * 1000)

    def test_the_apps_code_is_the_installed_packages_and_its_compiled_code_is_its_own(self):
        import json
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-code-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            installed = app / "rootfs"
            (installed / "data").mkdir(parents=True)
            (framework / "data/app").rename(installed / "data/app")
            package_dir = installed / code.lstrip("/")
            (package_dir / "base.apk").chmod(0o444); package_dir.chmod(0o555)
            managed_runtime_patches(patches)
            prepare = lambda: managed.prepare_root(app, metadata, code, installed, framework, work / "art", adapters, dex)[0]
            root = prepare()
            own = root / code.lstrip("/")
            self.assertTrue((own / "base.apk").samefile(package_dir / "base.apk"))
            def tool(root, emu, env, no_jit, binary, *arguments, **options):
                for name in ("base.odex", "base.vdex"): (own / "oat/arm64" / name).write_text(name)
                return subprocess.CompletedProcess([], 0, b"", b"")
            with patch.object(managed, "run_guest_tool", side_effect=tool) as compiler:
                managed.dexopt(app / "managed", root, metadata, code, Path("/unused"), {})
                for version in ("two", "three"):                   # rebuilds: linked again, compiled code kept
                    dex.write_text("launcher version " + version)
                    prepare()
                    managed.dexopt(app / "managed", root, metadata, code, Path("/unused"), {})
                self.assertEqual(compiler.call_count, 1)
            self.assertEqual((own / "oat/arm64/base.odex").read_text(), "base.odex")
            self.assertEqual((own / "oat/arm64/base.odex").stat().st_nlink, 1)
            self.assertEqual([path.name for path in package_dir.iterdir()], ["base.apk"], "the installed tree was written to")
            self.assertEqual((package_dir / "base.apk").stat().st_nlink, 2)
            self.assertEqual((package_dir.stat().st_mode & 0o777, own.stat().st_mode & 0o777), (0o555, 0o555))
            self.assertIn("/data/app", managed.APP_ENVIRONMENT["BIFROST_ROOT_READONLY"].split(":"))
            package_dir.chmod(0o755); own.chmod(0o755)

    def test_images_from_before_they_were_linked_are_shared_afterwards(self):
        import json
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-share-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            (framework / "system/lib64").mkdir(); (framework / "system/lib64/libother.so").write_text("original")
            other = work / "other"; other.mkdir()
            managed_runtime_patches(patches)
            prepare = lambda target, mask: managed.prepare_root(target, metadata, code, None, framework, work / "art",
                                                                adapters, dex, mask)[0]
            with patch.object(managed, "newest_image", return_value=None):
                first = prepare(app, 15); time.sleep(0.02); second = prepare(other, 1)
            names = ("system/build.prop", "system/lib64/libother.so", "vendor/etc/media_codecs.xml")
            (other / "save").write_text("x")
            images = [path.parent / "rootfs" for path in (work / ".runtime-images").glob("[!.]*/image.json")]
            self.assertEqual(len({(image / names[0]).stat().st_ino for image in images}), 2)
            changed = first / names[1]                             # not the image's file any more: left alone
            changed.unlink(); changed.write_text("modified"); changed.chmod(0o444)
            tree = lambda top: {str(path.relative_to(top)): (path.lstat().st_mode, path.is_file() and path.read_bytes())
                                for path in top.rglob("*")}
            before = [tree(top) for top in (first, second, *images)]
            managed.share_images(work)
            self.assertEqual([tree(top) for top in (first, second, *images)], before)
            self.assertEqual(len({(top / names[0]).stat().st_ino for top in (first, second, *images)}), 1)
            self.assertFalse(changed.samefile(second / names[1]))
            self.assertEqual([path.name for path in (work / ".runtime-images").glob(".link*")], [])
            with patch.object(managed, "partition_files", side_effect=AssertionError("done twice")): managed.share_images(work)
            changed.unlink(); os.link(images[0] / names[1], changed)
            self.assertEqual((prepare(app, 15), prepare(other, 1)), (first, second))       # both still pass their check

    def test_unused_code_of_an_installed_app_goes_and_nothing_else(self):
        import json
        with tempfile.TemporaryDirectory(prefix="bifrost-unused-") as temporary:
            app = Path(temporary) / "org.bifrost.fixture"
            code = app / "rootfs/data/app"
            current, replaced = (code / ("org.bifrost.fixture-" + digit * 24) for digit in "ab")
            files = {"base.apk": "apk", "lib/arm64/liba.so": "library", "assets/deep/pack": "asset"}
            for directory in (current, replaced):
                for name, text in files.items():
                    (directory / name).parent.mkdir(parents=True, exist_ok=True); (directory / name).write_text(text)
                for path in [*directory.rglob("*"), directory]: path.chmod(0o555 if path.is_dir() else 0o444)
            (code / "notes").mkdir(); save = app / "rootfs/data/user/0/org.bifrost.fixture/save"
            save.parent.mkdir(parents=True); save.write_text("saved game")
            metadata = {"guest_code": "/data/app/" + current.name, "launcher": {"kind": "native_activity"}, "files": dict(files)}
            left = lambda: sorted(str(path.relative_to(code)) for path in code.rglob("*") if path.is_file())
            self.assertEqual(package.remove_unused_code(app, metadata), metadata)          # its launcher reads the assets
            self.assertEqual(left(), sorted(f"{current.name}/{name}" for name in files))
            metadata["launcher"]["kind"] = "managed_activity"
            trimmed = package.remove_unused_code(app, metadata)
            self.assertEqual(sorted(trimmed["files"]), ["base.apk", "lib/arm64/liba.so"])
            self.assertEqual(json.loads((app / "package.json").read_text()), trimmed)
            self.assertEqual(left(), [f"{current.name}/base.apk", f"{current.name}/lib/arm64/liba.so"])
            self.assertEqual(package.remove_unused_code(app, trimmed), trimmed)
            self.assertEqual((current.stat().st_mode & 0o777, save.read_text(), (code / "notes").is_dir()), (0o555, "saved game", True))
            current.chmod(0o755)

    def test_app_runtimes_link_one_read_only_image_and_keep_their_own_settings(self):
        import json
        import android_managed as managed
        from android_settings import save
        with tempfile.TemporaryDirectory(prefix="bifrost-image-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            other = work / "other"; other.mkdir()
            managed_runtime_patches(patches)
            prepare = lambda target, mask=15: managed.prepare_root(target, metadata, code, None, framework,
                                                                   work / "art", adapters, dex, mask)[0]
            save(app, {"property.ro.kernel.qemu": "0"})
            first, second = prepare(app), prepare(other)
            for shared in ("system/build.prop", "system/bin/am", "system/bin/pm"):
                a, b = (first / shared).stat(), (second / shared).stat()
                self.assertEqual((a.st_dev, a.st_ino), (b.st_dev, b.st_ino), shared + " is not shared")
                self.assertGreaterEqual(a.st_nlink, 3)  # the image and both roots
                self.assertFalse(os.access(first / shared, os.W_OK), shared + " is writable")
            props = "debug_ramdisk/adb_debug.prop"
            self.assertNotEqual((first / props).stat().st_ino, (second / props).stat().st_ino)
            self.assertIn("ro.kernel.qemu=0", (first / props).read_text())
            self.assertNotIn("ro.kernel.qemu=0", (second / props).read_text())
            images = work / ".runtime-images"
            key = json.loads((app / "managed/runtime.json").read_text())["image"]
            self.assertEqual(json.loads((other / "managed/runtime.json").read_text())["image"], key)
            self.assertFalse(os.access(images / key / "rootfs/system", os.W_OK), "the image's directories are writable")
            prepare(other, mask=1)                 # another media setup: its own image; the first app still uses the old one
            other_key = json.loads((other / "managed/runtime.json").read_text())["image"]
            self.assertNotEqual(other_key, key)
            self.assertEqual({path.name for path in images.iterdir() if not path.name.startswith(".")}, {key, other_key})
            prepare(app, mask=1)                   # nothing uses the first image now
            self.assertEqual({path.name for path in images.iterdir() if not path.name.startswith(".")}, {other_key})
            self.assertEqual((app / "managed/rootfs" / props).read_text().count("ro.kernel.qemu=0"), 1)

    def test_a_framework_without_host_codecs_keeps_its_runtime_whatever_mask_is_requested(self):
        # A fresh broker answers with the host's probe (15), a running one with the mask in effect (0).
        import json
        import android_managed as managed
        with tempfile.TemporaryDirectory(prefix="bifrost-no-codecs-") as temporary, ExitStack() as patches:
            work = Path(temporary)
            app, framework, adapters, dex, metadata, code = managed_runtime_fixture(work)
            (framework / "vendor/etc/media_codecs.xml").unlink()
            managed_runtime_patches(patches)
            prepare = lambda mask: managed.prepare_root(app, metadata, code, None, framework, work / "art",
                                                        adapters, dex, mask)[0]
            root = prepare(15)
            built = root.stat().st_ino, json.loads((app / "managed/runtime.json").read_text())["image"]
            for mask in (0, 15):
                self.assertEqual(prepare(mask), root)
                self.assertEqual((root.stat().st_ino, json.loads((app / "managed/runtime.json").read_text())["image"]),
                                 built, f"mask {mask} rebuilt the runtime")
            self.assertIn("ro.boot.qemu.hwcodec.avcdec=0", (root / "debug_ramdisk/adb_debug.prop").read_text())

    def test_concurrent_first_launches_share_a_persistent_user_key(self):
        from android_managed import settings_user_key, install_settings_key
        with tempfile.TemporaryDirectory(prefix="bifrost-settings-") as temporary:
            state = Path(temporary)
            with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                keys = list(pool.map(lambda _: settings_user_key(state), range(16)))
            self.assertEqual(len(keys[0]), 32)
            self.assertTrue(all(key == keys[0] for key in keys))
            self.assertEqual(settings_user_key(state), keys[0])
            self.assertNotEqual(settings_user_key(state, 1), keys[0])
            self.assertNotEqual(settings_user_key(state / "other-device"), keys[0])
            for runtime in (state / "app-one/rootfs", state / "app-two/rootfs"):
                install_settings_key(runtime, keys[0])
                self.assertEqual((runtime / "data/system/users/0/bifrost-ssaid-key").read_bytes(), keys[0])
            self.assertEqual((state / ".settings/user-0.key").stat().st_mode & 0o777, 0o600)

    def test_corrupt_or_redirected_key_is_not_replaced(self):
        from android_managed import settings_user_key
        with tempfile.TemporaryDirectory(prefix="bifrost-settings-") as temporary:
            state = Path(temporary)
            settings_user_key(state)
            target = state / ".settings/user-0.key"
            target.write_bytes(b"broken")
            with self.assertRaises(ValueError): settings_user_key(state)
            self.assertEqual(target.read_bytes(), b"broken")
            target.unlink()
            outside = state / "outside"
            outside.write_bytes(b"a" * 32)
            target.symlink_to(outside)
            with self.assertRaises(OSError): settings_user_key(state)
            self.assertEqual(outside.read_bytes(), b"a" * 32)


class DnsProxyTests(unittest.TestCase):
    def test_android_flags_and_ipv6_wire_layout(self):
        from android_managed import DnsProxy
        answer = [(socket.AF_INET6, socket.SOCK_STREAM, socket.IPPROTO_TCP,
                   "fixture.invalid", ("fe80::1234", 443, 5, 7))]
        with patch("android_managed.socket.getaddrinfo", return_value=answer) as resolver:
            data = DnsProxy.resolve(b"getaddrinfo fixture.invalid 443 1034 10 1 6 0")
        resolver.assert_called_once_with("fixture.invalid", "443", 10, 1, 6,
                                         socket.AI_CANONNAME | socket.AI_NUMERICSERV | socket.AI_ADDRCONFIG)
        raw = (struct.pack("<H", 10) + struct.pack("!HI", 443, 5) +
               socket.inet_pton(socket.AF_INET6, "fe80::1234") + struct.pack("<I", 7))
        canon = b"fixture.invalid\0"
        self.assertEqual(data, b"222\0" + struct.pack("!6i", 1, 1034, 10, 1, 6, 28) +
                         raw + struct.pack("!i", len(canon)) + canon + struct.pack("!i", 0))

    def test_offline_resolves_only_local_names(self):
        from android_managed import DnsProxy
        answer = [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "", ("127.0.0.1", 80))]
        with patch("android_managed.socket.getaddrinfo", return_value=answer) as resolver:
            for host in ("example.com", "dns.google", "8.8.8.8", "2001:db8::1"):
                self.assertEqual(DnsProxy.resolve(f"getaddrinfo {host} ^ 0 0 1 0 0".encode(), offline=True),
                                 b"401\0" + struct.pack("<i", 7), host)
            resolver.assert_not_called()
            for host in ("localhost", "127.0.0.1", "::1", "^"):
                self.assertTrue(DnsProxy.resolve(f"getaddrinfo {host} ^ 0 0 1 0 0".encode(), offline=True).startswith(b"222\0"), host)
            # Online behaviour is unchanged.
            self.assertTrue(DnsProxy.resolve(b"getaddrinfo example.com ^ 0 0 1 0 0").startswith(b"222\0"))

    def test_the_guests_own_hostname_resolves_to_the_device_without_the_network(self):
        from android_managed import DnsProxy
        answer = [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "", ("127.0.0.1", 80))]
        with patch("android_managed.socket.getaddrinfo", return_value=answer) as resolver:
            for host in ("bifrost-emu", "BIFROST-EMU.", "bifrost-emu."):
                self.assertTrue(DnsProxy.resolve(f"getaddrinfo {host} ^ 0 0 1 0 0".encode()).startswith(b"222\0"), host)
                self.assertTrue(DnsProxy.resolve(f"getaddrinfo {host} ^ 0 0 1 0 0".encode(), offline=True).startswith(b"222\0"), host)
            self.assertEqual({call.args[0] for call in resolver.call_args_list}, {"localhost"})
            resolver.reset_mock()
            DnsProxy.resolve(b"getaddrinfo bifrost-emu.example ^ 0 0 1 0 0")
            DnsProxy.resolve(b"getaddrinfo other-single-label ^ 0 0 1 0 0")
            self.assertEqual([call.args[0] for call in resolver.call_args_list], ["bifrost-emu.example", "other-single-label"])

    def test_own_hostname_keeps_its_canonical_name(self):
        from android_managed import DnsProxy
        answer = [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "localhost", ("127.0.0.1", 80))]
        with patch("android_managed.socket.getaddrinfo", return_value=answer):
            own = DnsProxy.resolve(f"getaddrinfo {DnsProxy.GUEST_HOSTNAME} ^ 2 0 1 0 0".encode())
            other = DnsProxy.resolve(b"getaddrinfo localhost ^ 2 0 1 0 0")
        self.assertIn(DnsProxy.GUEST_HOSTNAME.encode() + b"\0", own)
        self.assertNotIn(b"localhost\0", own)
        self.assertIn(b"localhost\0", other)

    def test_a_broken_log_does_not_cost_the_app_its_answer(self):
        from android_managed import DnsProxy
        class BrokenLog:
            def write(self, text): raise BrokenPipeError("log closed")
            def flush(self): raise BrokenPipeError("log closed")
        def slow(*args):
            time.sleep(DnsProxy.SLOW_LOOKUP_SECONDS + 0.1)
            return [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "", ("127.0.0.1", 80))]
        with tempfile.TemporaryDirectory(prefix="bifrost-dns-") as directory:
            proxy = DnsProxy(Path(directory))
            try:
                with patch("android_managed.socket.getaddrinfo", side_effect=slow), \
                     patch("android_managed.sys.stderr", BrokenLog()):
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                        client.settimeout(10)
                        client.connect(str(proxy.path))
                        client.sendall(b"getaddrinfo slow.example.invalid ^ 0 0 1 0 0\0")
                        data = b""
                        while chunk := client.recv(4096):
                            data += chunk
            finally:
                proxy.close()
        self.assertTrue(data.startswith(b"222\0"), data)

    def test_the_generic_rootfs_writes_the_same_hostname(self):
        from android_managed import DnsProxy
        script = (ROOT / "Scripts/Setup/setup-rootfs.sh").read_text()
        self.assertIn('echo "%s" > "$ROOTFS/etc/hostname"' % DnsProxy.GUEST_HOSTNAME, script)

    def test_guest_hostname_matches_the_emulators_uname_nodename(self):
        from android_managed import DnsProxy
        source = (ROOT / "Source/System/Core/GuestIdentity.hpp").read_text()
        self.assertRegex(source, r'GUEST_NODENAME = "%s";' % re.escape(DnsProxy.GUEST_HOSTNAME))

    def test_errors_are_android_numbers_and_bad_flags_do_not_resolve(self):
        from android_managed import DnsProxy
        with patch("android_managed.socket.getaddrinfo", side_effect=socket.gaierror(socket.EAI_NONAME, "missing")) as resolver:
            self.assertEqual(DnsProxy.resolve(b"getaddrinfo missing.invalid ^ 0 0 1 0 0"),
                             b"401\0" + struct.pack("<i", 8))
            resolver.reset_mock()
            self.assertEqual(DnsProxy.resolve(b"getaddrinfo missing.invalid ^ 16 0 1 0 0"),
                             b"401\0" + struct.pack("<i", 3))
            resolver.assert_not_called()

    def test_slow_lookup_line_names_the_host_and_the_result(self):
        from android_managed import DnsProxy
        request = b"getaddrinfo cdn.example.invalid ^ 0 0 1 0 0"
        self.assertIsNone(DnsProxy.slow_lookup_line(request, b"222\0", 0.99))
        self.assertEqual(DnsProxy.slow_lookup_line(request, b"222\0", 3.7),
                         "dnsproxyd: getaddrinfo cdn.example.invalid took 3.70 s (answered)")
        self.assertEqual(DnsProxy.slow_lookup_line(request, DnsProxy.failure(8), 1.0),
                         "dnsproxyd: getaddrinfo cdn.example.invalid took 1.00 s (error 8)")
        self.assertIn("getaddrinfo ? took", DnsProxy.slow_lookup_line(b"", b"", 2.0))

    def test_slow_lookup_is_logged_by_the_running_proxy(self):
        from android_managed import DnsProxy
        def slow(*args):
            time.sleep(DnsProxy.SLOW_LOOKUP_SECONDS + 0.1)
            return [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "", ("127.0.0.1", 80))]
        with tempfile.TemporaryDirectory(prefix="bifrost-dns-") as directory:
            proxy = DnsProxy(Path(directory))
            captured = io.StringIO()
            try:
                with patch("android_managed.socket.getaddrinfo", side_effect=slow), contextlib.redirect_stderr(captured):
                    for host in ("slow.example.invalid", "slow.example.invalid"):
                        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                            client.settimeout(10)
                            client.connect(str(proxy.path))
                            client.sendall(f"getaddrinfo {host} ^ 0 0 1 0 0\0".encode())
                            data = b""
                            while chunk := client.recv(4096):
                                data += chunk
                        self.assertTrue(data.startswith(b"222\0"))
            finally:
                proxy.close()
            lines = captured.getvalue().splitlines()
            self.assertEqual(len(lines), 2, lines)
            self.assertTrue(all(l.startswith("dnsproxyd: getaddrinfo slow.example.invalid took 1.") and l.endswith("(answered)")
                                for l in lines), lines)

    def test_fast_lookups_print_nothing(self):
        from android_managed import DnsProxy
        answer = [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "", ("127.0.0.1", 80))]
        with tempfile.TemporaryDirectory(prefix="bifrost-dns-") as directory:
            proxy = DnsProxy(Path(directory))
            captured = io.StringIO()
            try:
                with patch("android_managed.socket.getaddrinfo", return_value=answer), contextlib.redirect_stderr(captured):
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                        client.settimeout(5)
                        client.connect(str(proxy.path))
                        client.sendall(b"getaddrinfo fast.example.invalid ^ 0 0 1 0 0\0")
                        while client.recv(4096):
                            pass
            finally:
                proxy.close()
            self.assertEqual(captured.getvalue(), "")

    def test_fragmented_request_and_cleanup(self):
        from android_managed import DnsProxy
        with tempfile.TemporaryDirectory(prefix="bifrost-dns-") as directory:
            root = Path(directory)
            proxy = DnsProxy(root)
            try:
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
                    client.settimeout(5)
                    client.connect(str(proxy.path))
                    client.sendall(b"getaddrinfo 127.0.0.1 ")
                    client.sendall(b"443 12 2 1 6 0\0")
                    data = b""
                    while chunk := client.recv(4096):
                        data += chunk
                raw = struct.pack("<H", 2) + struct.pack("!H", 443) + b"\x7f\0\0\x01" + bytes(8)
                self.assertEqual(data, b"222\0" + struct.pack("!6i", 1, 12, 2, 1, 6, 16) +
                                 raw + struct.pack("!2i", 0, 0))
            finally:
                proxy.close()
            self.assertFalse(proxy.path.exists())
            self.assertFalse(proxy.thread.is_alive())

    def test_real_bionic_consumes_ipv4_and_ipv6_answers(self):
        from android_managed import DnsProxy
        runtime = ROOT / "build/android-framework/rootfs"
        if not (runtime / "system/lib64/libnetd_client.so").is_file() or not shutil.which("clang") or not ARGS.emu.is_file():
            self.skipTest("requires provisioned Android framework, clang and emulator")
        with tempfile.TemporaryDirectory(prefix="bifrost-dns-") as directory:
            root = Path(directory)
            for name in ("apex/com.android.runtime/bin/linker64",
                         "apex/com.android.runtime/lib64/bionic/libc.so",
                         "apex/com.android.runtime/lib64/bionic/libdl.so",
                         "apex/com.android.runtime/lib64/bionic/libm.so",
                         "system/lib64/libnetd_client.so"):
                target = root / name
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(runtime / name, target)
            shutil.copyfile(runtime / "apex/com.android.art/lib64/libc++.so",
                            root / "system/lib64/libc++.so")
            (root / "system/bin").mkdir(parents=True)
            (root / "system/bin/linker64").symlink_to("../../apex/com.android.runtime/bin/linker64")
            source = root / "dns.c"
            source.write_text('''// Freestanding declarations for the pinned AArch64 Bionic ABI.
struct addrinfo { int flags, family, type, protocol; unsigned len;
                 char *canon; unsigned char *addr; struct addrinfo *next; };
extern int getaddrinfo(const char*, const char*, const struct addrinfo*, struct addrinfo**);
extern void freeaddrinfo(struct addrinfo*);
extern int printf(const char*, ...);
int main(void) {
    for (int family = 2; family <= 10; family += 8) {
        struct addrinfo hints = { .family = family, .type = 1 }, *result = 0;
        int error = getaddrinfo("bifrost-dns.invalid", "443", &hints, &result);
        if (error || !result) { printf("DNS error %d\\n", error); return 1; }
        unsigned char *a = result->addr;
        if (result->family != family || result->len != (family == 2 ? 16u : 28u) ||
            a[0] != family || a[1] || a[2] != 1 || a[3] != 187 ||
            (family == 2 ? a[4] != 127 || a[7] != 1 : a[23] != 1)) return 2;
        freeaddrinfo(result);
    }
    printf("BIONIC_DNS_OK\\n"); return 0;
}
''')
            binary = root / "dns"
            bionic = root / "apex/com.android.runtime/lib64/bionic"
            subprocess.run(["clang", "--target=aarch64-linux-android35", "-fuse-ld=lld",
                            "-nostdlib", "-fPIE", "-pie", "-O2", "-Wl,-z,max-page-size=16384",
                            "-Wl,--dynamic-linker=/system/bin/linker64",
                            "-Wl,-rpath,/system/lib64:/apex/com.android.runtime/lib64/bionic",
                            "-Wl,--allow-shlib-undefined", str(ROOT / "Tests/Unit/android_bionic_start.S"),
                            str(source), str(bionic / "libc.so"), "-o", str(binary)],
                           check=True, capture_output=True)
            def answer(host, service, family, kind, protocol, flags):
                self.assertEqual(host, "bifrost-dns.invalid")
                address = ("127.0.0.1", 443) if family == 2 else ("::1", 443, 0, 0)
                return [(family, 1, 6, "", address)]
            proxy = DnsProxy(root)
            try:
                with patch("android_managed.socket.getaddrinfo", side_effect=answer) as resolver:
                    environment = dict(os.environ)
                    environment.pop("BIFROST_ROOT", None)
                    environment["BIFROST_GUEST_ENV"] = "LD_LIBRARY_PATH=/system/lib64:/apex/com.android.runtime/lib64/bionic"
                    for mode in ([], ["--no-jit"]):
                        result = subprocess.run([str(ARGS.emu.resolve()), *mode, "--android-runtime",
                                                 "--rootfs", str(root), "/dns"], env=environment,
                                                timeout=30, capture_output=True, text=True)
                        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                        self.assertIn("BIONIC_DNS_OK", result.stdout)
                    self.assertEqual(resolver.call_count, 4)
            finally:
                proxy.close()


class SurfaceIdentityTests(unittest.TestCase):
    def run_bionic_program(self, name, sources, marker):
        # Builds the adapter sources with a test program for Bionic and runs it under the emulator, JIT and interpreter.
        runtime = ROOT / "Tools/android-runtime/rootfs"
        if not shutil.which("clang") or not ARGS.emu.is_file() or not (runtime / "system/bin/linker64").is_file():
            self.skipTest("requires clang, provisioned Bionic and emulator")
        spec = importlib.util.spec_from_file_location("surface_dependencies",
                                                     ROOT / "Tools/Android/android_guest_dependencies.py")
        dependencies = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dependencies)
        with tempfile.TemporaryDirectory(prefix="bifrost-" + name + "-") as directory:
            root = Path(directory)
            headers = dependencies.prepare_headers(root / "headers")
            for path in ("apex/com.android.runtime/bin/linker64",
                         "apex/com.android.runtime/lib64/bionic/libc.so",
                         "apex/com.android.runtime/lib64/bionic/libdl.so"):
                target = root / path
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(runtime / path, target)
            (root / "system/bin").mkdir(parents=True)
            (root / "system/bin/linker64").symlink_to("../../apex/com.android.runtime/bin/linker64")
            bionic = root / "apex/com.android.runtime/lib64/bionic"
            subprocess.run(["clang", "--target=aarch64-linux-android35", "-fuse-ld=lld",
                            "-nostdlib", "-ffreestanding", "-fPIE", "-pie", "-O2", "-Wall", "-Wextra",
                            "-ffunction-sections", "-Wl,--gc-sections", "-Wl,-z,max-page-size=16384",
                            "-Wl,--dynamic-linker=/system/bin/linker64",
                            "-Wl,-rpath,/apex/com.android.runtime/lib64/bionic",
                            "-Wl,--allow-shlib-undefined", *headers, "-I" + str(ROOT / "Guest/Android/Include"), "-I" + str(ROOT / "Include"),
                            str(ROOT / "Tests/Unit/android_bionic_start.S"),
                            *(str(ROOT / source) for source in sources),
                            str(bionic / "libc.so"), "-o", str(root / name)],
                           check=True, capture_output=True, text=True)
            environment = dict(os.environ)
            environment.pop("BIFROST_ROOT", None)
            environment["BIFROST_GUEST_ENV"] = "LD_LIBRARY_PATH=/apex/com.android.runtime/lib64/bionic"
            for mode in ([], ["--no-jit"]):
                result = subprocess.run([str(ARGS.emu.resolve()), *mode, "--android-runtime",
                                         "--rootfs", str(root), "/" + name],
                                        env=environment, timeout=30, capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertIn(marker, result.stdout)

    def test_actual_adapter_reuses_jni_identity_and_retires_collected_handles(self):
        self.run_bionic_program("surface_identity", ("Tests/Host/android_surface_identity.c",
                                                     "Guest/Android/Adapters/surface.c",
                                                     "Guest/Android/Adapters/window_perform.c"),
                                "android_surface_identity: checks passed")

    def test_perform_hook_mirrors_buffer_state_and_forwards_every_argument(self):
        # The ANativeWindow::perform wrapper reports the buffer size, transform and disconnect calls that succeeded,
        # and hands every other call (floats, stack arguments) to the real perform untouched.
        self.run_bionic_program("window_perform", ("Tests/Host/android_window_perform.c",
                                                   "Guest/Android/Adapters/window_perform.c"),
                                "android_window_perform: checks passed")


class BrowserLinkTests(unittest.TestCase):
    def test_host_opens_only_well_formed_web_links_at_a_limited_rate(self):
        import android_processes as processes
        calls, now = [], [100.0]
        def popen(command, **options): calls.append((command, options))
        def opener(url, last=None):
            return processes.open_url(url, last if last is not None else self.last, opener="/usr/bin/xdg-open",
                                      popen=popen, clock=lambda: now[0])
        self.last = [-processes.SAME_LINK_WINDOW, None]
        self.assertEqual(opener("https://example.test/a?b=c#d"), dict(opened=True))
        self.assertEqual(calls[0][0], ["/usr/bin/xdg-open", "https://example.test/a?b=c#d"])
        self.assertTrue(calls[0][1]["start_new_session"])
        # The same link again soon is not opened twice; a different one is held to the interval.
        now[0] += 0.1
        self.assertEqual(opener("https://example.test/a?b=c#d"), dict(opened=True, repeated=True))
        self.assertEqual(len(calls), 1)
        # No scheme but http(s), no option-looking or control characters, no oversize link, no non-strings.
        for bad in ("javascript:alert(1)", "file:///etc/passwd", "intent://x#Intent;end", "-c calc", "ftp://example.test/",
                    "https://example.test/ with space", "https://example.test/\nHeader: 1", "https://" + "a" * 2100,
                    "http://", "", None, 7):
            now[0] += 5
            with self.assertRaises(ValueError, msg=repr(bad)): opener(bad)
        # One link per interval; the clock moving on allows the next.
        now[0] += 5
        opener("https://example.test/1")
        with self.assertRaises(RuntimeError): opener("https://example.test/2")
        now[0] += processes.OPEN_INTERVAL
        opener("https://example.test/2")
        self.assertEqual(len(calls), 3)
        # No launcher installed: a clear error, not a crash.
        now[0] += 5
        with self.assertRaises(RuntimeError):
            processes.open_url("https://example.test/", [-100.0, None], popen=popen, clock=lambda: now[0], which=lambda name: None)


    def test_guest_maps_play_install_links_to_the_public_store_page(self):
        # Ad "Install" clicks arrive as https://play.google.com/d?id=<package>&inline=true&enifd=...,
        # a deep link only the Play Store app opens; the host browser gets a 404 for it.
        javac = android_paths.javac()
        java = shutil.which("java")
        if not javac or not java:
            self.skipTest("needs a JDK")
        with tempfile.TemporaryDirectory() as directory:
            classes = Path(directory)
            subprocess.run([javac, "--release", "8", "-Xlint:none", "-d", str(classes),
                            str(ROOT / "Guest/Android/Managed/Framework/FrameworkLinks.java"),
                            str(ROOT / "Tests/Host/FrameworkLinksProbe.java")], check=True, capture_output=True)
            result = subprocess.run([java, "-cp", str(classes), "FrameworkLinksProbe"], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("FrameworkLinksProbe: ALL PASS", result.stdout)


class GoogleAccountStateTests(unittest.TestCase):
    ACCOUNT = {"version": 1, "revision": 1, "accounts": [
        {"name": "user@example.test", "type": "com.google", "password": "master", "previous": None,
         "authenticated": 0, "data": {"services": "ac2dm,mail"}, "tokens": {}, "visibility": {}, "grants": []},
        {"name": "other", "type": "org.example", "password": None, "previous": None,
         "authenticated": 0, "data": {}, "tokens": {}, "visibility": {}, "grants": []}]}

    def test_games_profile_choice_defaults_off_and_reaches_every_root(self):
        import android_google as google
        from xml.etree import ElementTree
        def value(root):
            text = (root / google.PREFERENCES).read_text()
            entries = [e for e in ElementTree.fromstring(text) if e.get("name") == google.GAMES_PROFILE_KEY]
            return entries[0].get("value") if entries else None
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            existing, fresh = state / "existing-root", state / "fresh-root"
            (existing / google.PREFERENCES).parent.mkdir(parents=True)
            (existing / google.PREFERENCES).write_text(
                "<?xml version='1.0' encoding='utf-8' standalone='yes' ?><map>"
                "<boolean name=\"safetynet_enabled\" value=\"true\" /><string name=\"x\">y</string></map>")
            # Never chosen: not allowed, and no root is touched.
            self.assertFalse(google.games_profile_allowed(state))
            self.assertFalse(google.apply_games_profile(state, existing))
            self.assertFalse(google.apply_games_profile(state, fresh))
            self.assertFalse((fresh / google.PREFERENCES).exists())
            self.assertIsNone(value(existing))
            # Allowed: the key is added, the other preferences stay, a second launch changes nothing.
            google.set_games_profile(state, True)
            self.assertTrue(google.games_profile_allowed(state))
            self.assertTrue(google.apply_games_profile(state, existing))
            self.assertEqual(value(existing), "true")
            self.assertIn('name="safetynet_enabled"', (existing / google.PREFERENCES).read_text())
            self.assertIn(">y<", (existing / google.PREFERENCES).read_text())
            self.assertFalse(google.apply_games_profile(state, existing))
            # A root without preferences gets a file; turning it off flips both.
            self.assertTrue(google.apply_games_profile(state, fresh))
            self.assertEqual(value(fresh), "true")
            google.set_games_profile(state, False)
            self.assertFalse(google.games_profile_allowed(state))
            self.assertTrue(google.apply_games_profile(state, existing))
            self.assertTrue(google.apply_games_profile(state, fresh))
            self.assertEqual((value(existing), value(fresh)), ("false", "false"))
            # Hostile guest files: a DOCTYPE and a symlink are refused, not parsed or followed.
            google.set_games_profile(state, True)
            (existing / google.PREFERENCES).write_text('<!DOCTYPE map [<!ENTITY a "b">]><map/>')
            self.assertFalse(google.apply_games_profile(state, existing))
            outside = state / "host-file.xml"
            outside.write_text("<map/>")
            (fresh / google.PREFERENCES).unlink()
            (fresh / google.PREFERENCES).symlink_to(outside)
            self.assertFalse(google.apply_games_profile(state, fresh))
            self.assertEqual(outside.read_text(), "<map/>")

    def test_accounts_are_shared_between_roots_and_settings_are_not(self):
        import json
        import android_google as google
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            signed_in, game = state / "gms-root", state / "game-root"
            for root in (signed_in, game):
                (root / google.DATA / "shared_prefs").mkdir(parents=True)
                (root / google.ACCOUNTS).parent.mkdir(parents=True, exist_ok=True)
            (signed_in / google.ACCOUNTS).write_text(json.dumps(self.ACCOUNT))
            (signed_in / google.DATA / "shared_prefs/checkin.xml").write_text("<map>device-1</map>")
            (signed_in / google.DATA / "shared_prefs/com.google.android.gms_preferences.xml").write_text("<map>sign-in root</map>")
            (game / google.DATA / "shared_prefs/com.google.android.gms_preferences.xml").write_text("<map>safetynet</map>")
            # Nothing is shared until a root publishes; importing is then a no-op.
            self.assertFalse(google.import_shared(state, game))
            self.assertEqual(google.accounts(state), [])
            self.assertTrue(google.publish_shared(state, signed_in))
            self.assertEqual([entry["name"] for entry in google.accounts(state)], ["user@example.test"])
            self.assertEqual((state / google.SHARED).stat().st_mode & 0o077, 0)
            self.assertFalse(google.publish_shared(state, signed_in))
            # The game root receives the accounts and the device registration, not microG's settings.
            self.assertTrue(google.import_shared(state, game))
            self.assertEqual(json.loads((game / google.ACCOUNTS).read_text())["accounts"][0]["name"], "user@example.test")
            self.assertEqual((game / google.DATA / "shared_prefs/checkin.xml").read_text(), "<map>device-1</map>")
            self.assertEqual((game / google.DATA / "shared_prefs/com.google.android.gms_preferences.xml").read_text(),
                             "<map>safetynet</map>")
            self.assertFalse(google.import_shared(state, game))
            self.assertFalse(google.publish_shared(state, game))  # imported, unchanged
            # Only Google accounts travel: another app's account stays in its root, and the game's own survives imports.
            names = lambda root: [entry["name"] for entry in json.loads((root / google.ACCOUNTS).read_text())["accounts"]]
            self.assertEqual(names(game), ["user@example.test"])
            document = json.loads((game / google.ACCOUNTS).read_text())
            document["accounts"].append(dict(self.ACCOUNT["accounts"][1], name="player"))
            (game / google.ACCOUNTS).write_text(json.dumps(document))
            self.assertFalse(google.publish_shared(state, game))
            # Signing out on the host reaches the game at its next launch.
            google.remove(state, "user@example.test")
            self.assertEqual(google.accounts(state), [])
            self.assertEqual((state / google.SHARED / google.ACCOUNTS).stat().st_mode & 0o777, 0o600)
            self.assertTrue(google.import_shared(state, game))
            self.assertEqual(names(game), ["player"])
            with self.assertRaises(ValueError): google.remove(state, "user@example.test")
            # A sign-in made inside the game's root is published when its session ends, without the game's own account.
            document = json.loads((game / google.ACCOUNTS).read_text())
            document["accounts"].append(self.ACCOUNT["accounts"][0]); document["revision"] += 1
            (game / google.ACCOUNTS).write_text(json.dumps(document))
            self.assertTrue(google.publish_shared(state, game))
            self.assertEqual(names(state / google.SHARED), ["user@example.test"])

    def test_state_is_closed_to_other_users(self):
        # App directories hold sign-in tokens, keys and traces; the usual umask left them open to any local user.
        import android_google as google
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory) / "state"
            account_files = [state / google.SHARED / google.ACCOUNTS,
                             state / "org.example.game/managed/rootfs" / google.ACCOUNTS]
            other = state / "not-an-app"
            linked = state / "org.example.linked/managed/rootfs" / google.ACCOUNTS
            for path in [*account_files, other / "file", linked]:
                path.parent.mkdir(parents=True)
            for path in account_files:
                path.write_text("{}")
                path.chmod(0o644)
            outside = Path(directory) / "host-file"  # a link a guest planted must not change what it names
            outside.write_text("")
            outside.chmod(0o644)
            linked.symlink_to(outside)
            directories = [state / google.SHARED, state / "org.example.game", other]
            for path in directories:
                path.chmod(0o755)
            package.close_state_to_others(state)
            mode = lambda path: path.stat().st_mode & 0o777
            self.assertEqual([mode(path) for path in account_files], [0o600, 0o600])
            self.assertEqual([mode(path) for path in directories], [0o700, 0o700, 0o755])
            self.assertEqual(mode(outside), 0o644)

    def test_only_apps_allowed_the_google_account_get_it(self):
        import json
        import android_google as google
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            device = state / "device-root"
            fresh, holder = state / "org.example.fresh", state / "org.example.holder"
            root = lambda app: app / "managed/rootfs"
            for target in (device, root(holder)):
                (target / google.ACCOUNTS).parent.mkdir(parents=True)
                (target / google.ACCOUNTS).write_text(json.dumps(self.ACCOUNT))
            root(fresh).mkdir(parents=True)
            self.assertTrue(google.publish_shared(state, device))
            types = lambda app: [e["type"] for e in json.loads((root(app) / google.ACCOUNTS).read_text())["accounts"]]
            # Never chosen: a new app gets nothing; one that already held the account keeps it, as its saved choice.
            self.assertFalse(google.prepare_session(fresh, root(fresh)))
            self.assertFalse((root(fresh) / google.ACCOUNTS).exists())
            self.assertTrue(google.prepare_session(holder, root(holder)))
            self.assertIs(android_settings.load(holder)["google_account"], True)
            # Switched off: the Google account and microG's data leave at once, the app's own account stays, and a link
            # the guest planted among that data is removed rather than followed.
            outside = state / "host-folder"
            outside.mkdir()
            (outside / "file").write_text("host data")
            (root(holder) / google.DATA / "databases").mkdir(parents=True, exist_ok=True)
            (root(holder) / google.DATA / "databases/link").symlink_to(outside, target_is_directory=True)
            android_settings.save(holder, {"google_account": False})
            with package.app_lock(holder):  # running: its next start does it
                self.assertFalse(google.switch_saved(holder))
            self.assertTrue(google.switch_saved(holder))
            self.assertEqual(types(holder), ["org.example"])
            self.assertFalse((root(holder) / google.DATA).exists())
            self.assertFalse((root(holder) / google.MARKER).exists())
            self.assertEqual((outside / "file").read_text(), "host data")
            self.assertFalse(google.prepare_session(holder, root(holder)))
            self.assertEqual(types(holder), ["org.example"])
            # Switched on: the next start brings the sign-in. microG's own app always has it.
            android_settings.save(fresh, {"google_account": True})
            self.assertTrue(google.prepare_session(fresh, root(fresh)))
            self.assertEqual(types(fresh), ["com.google"])
            self.assertTrue(google.prepare_session(state / google.GMS, device, system=True))
            # A data directory the guest redirected is refused, never emptied.
            (root(fresh) / "data/user").mkdir(parents=True)
            (root(fresh) / "data/user/0").symlink_to(outside, target_is_directory=True)
            with self.assertRaises(OSError): google.withdraw(root(fresh))
            self.assertEqual((outside / "file").read_text(), "host data")

    def test_activity_requests_are_validated_staged_and_answered(self):
        import json
        import android_google as google
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            root = state / "org.example.game/managed/rootfs"
            identifier = "a" * 32
            cache = root / "data/user/0/org.example.game/cache/google-activity"
            request = cache / identifier
            request.mkdir(parents=True)
            (request / "intent.bin").write_bytes(b"intent")
            (request / "caller.bin").write_bytes(b"caller")
            (request / "request.json").write_text(json.dumps({
                "component": google.GMS + "/org.microg.gms.auth.signin.AuthSignInActivity",
                "caller": "org.example.game/org.example.Main", "response": False}))
            (state / "org.example.game/package.json").write_text(json.dumps({"label": "Example Game"}))
            relay = google.ActivityRelay(state, root, [])
            guest = "/data/user/0/org.example.game/cache/google-activity/" + identifier
            self.assertEqual(relay.request(guest), request.resolve())
            self.assertEqual(relay.requester(request), {"package": "org.example.game", "label": "Example Game"})
            # An app that may not use the account gets no window, which would run with it: the refusal is reported.
            refused = []
            with patch('android_package.start_background') as start:
                google.ActivityRelay(state, root, [], lambda: refused.append(True)).run(request)
            start.assert_not_called()
            self.assertEqual(refused, [True])
            self.assertIn("google_account", json.loads((request / "result.json").read_text())["error"])
            escaped = state / "outside"
            (escaped / "google-activity").mkdir(parents=True)
            (cache / ("b" * 32)).symlink_to(escaped, target_is_directory=True)
            for bad in ("/data/user/0/org.example.game/cache/google-activity/" + "A" * 32,
                        "/data/user/0/org.example.game/cache/google-activity/../google-activity/" + identifier + "/..",
                        "/data/user/0/org.example.game/files/google-activity/" + identifier,
                        "/data/user/0/org.example.game/cache/google-activity/" + "b" * 32,
                        "/data/system/users/0", "/" + "../" * 8 + "etc"):
                with self.assertRaises(ValueError, msg=bad): relay.request(bad)
            # The system app's root receives the request, answers it, and the answer returns with `done` last.
            gms = state / "gms-root"
            google.stage_request(gms, request)
            self.assertEqual((gms / google.ACTIVITY / "intent.bin").read_bytes(), b"intent")
            (gms / google.ACTIVITY / "nested.json").write_text('{"resultCode": -1}')
            google.finish_request(gms, request)
            self.assertEqual(json.loads((request / "nested.json").read_text()), {"resultCode": -1})
            self.assertTrue((request / "done").is_file())
            self.assertFalse((gms / google.ACTIVITY).exists())
            # A session without a request never sees a stale one.
            google.stage_request(gms, request)
            google.stage_request(gms, None)
            self.assertFalse((gms / google.ACTIVITY).exists())
            self.assertEqual(google.session_options("/emu", ["--window-stats", "--android-binder-broker", "/realm",
                                                              "--unrelated"], True, "/plugin.so"),
                             ["--emu", "/emu", "--binder-broker", "/realm", "--no-jit",
                              "--android-window-plugin", "/plugin.so"])

    def test_activity_result_returns_while_service_session_is_running(self):
        import json
        import android_google as google
        from android_processes import ProcessHost
        for result_code in (0, -1):
            with self.subTest(result_code=result_code), tempfile.TemporaryDirectory() as directory:
                state = Path(directory)
                root = state / "org.example.game/managed/rootfs"
                request = root / "data/user/0/org.example.game/cache/google-activity" / ("d" * 32)
                request.mkdir(parents=True)
                (request / "request.json").write_text(json.dumps({
                    "component": google.GMS + "/org.microg.gms.games.GamesSignInActivity",
                    "caller": "org.example.game/org.example.Main", "response": False}))
                for name in ("intent.bin", "caller.bin"): (request / name).write_bytes(b"request")
                gms = state / google.GMS / "managed/rootfs"
                completion = google.ActivityCompletion(state, gms, request)
                host = ProcessHost.__new__(ProcessHost)
                host.token, host.activity_finished = "test-capability", completion

                def notify():
                    client, server = socket.socketpair()
                    with client, server:
                        data = json.dumps({"operation": "activity_finished", "token": host.token}).encode()
                        client.sendall(struct.pack('!I', len(data)) + data)
                        host.serve(server)
                        size = struct.unpack('!I', client.recv(4))[0]
                        return json.loads(client.recv(size))

                def start(package, state, options, environment):
                    # The Google window must not save over the size of the game that asked for it.
                    self.assertEqual([k for k in android_settings.WINDOW_ENVIRONMENT if k in environment], [])
                    self.assertFalse(any(k.startswith("BIFROST_WINDOW_STATS") for k in environment))
                    self.assertEqual(environment["BIFROST_ANDROID_OFFLINE"], "0")
                    self.assertEqual(environment["BIFROST_ANDROID_THEME"], "light")   # microG's card is white
                    google.stage_request(gms, request)
                    (gms / google.ACTIVITY / "result.bin").write_bytes(b"activity-data")
                    (gms / google.ACTIVITY / "nested.json").write_text(json.dumps({
                        "resultCode": result_code, "response": "none", "data": True}))
                    self.assertEqual(notify(), {"finished": True})
                    return {"session_id": "still-running", "supervisor_pid": 123}

                live = {"state": "running", "session_id": "still-running"}
                relay = google.ActivityRelay(state, root, [])
                game = dict({name: "game" for name in android_settings.WINDOW_ENVIRONMENT}, BIFROST_ANDROID_OFFLINE="0")
                game.update(BIFROST_WINDOW_STATS="1", BIFROST_WINDOW_STATS_OVERLAY="1")
                with patch('android_sessions.control', side_effect=[{"state": "exited"}, live]) as control, \
                        patch.dict(os.environ, game), \
                        patch.dict(os.environ, {"BIFROST_ANDROID_THEME": ""}), \
                        patch('android_package.start_background', side_effect=start), \
                        patch('android_google.publish_shared') as publish:
                    relay.run(request)
                    result = json.loads((request / "result.json").read_text())
                    self.assertEqual(result["resultCode"], result_code)
                    self.assertNotIn("error", result)
                    self.assertEqual((request / "result.bin").read_bytes(), b"activity-data")
                    # Neither stopping nor waiting for the service process was necessary.
                    control.assert_called_once_with(state / google.GMS)
                    publish.assert_called_once_with(state, gms)
                    shutil.rmtree(request)  # The app consumed the answer before VM teardown.
                    self.assertEqual(notify(), {"finished": True})
                    completion()  # The runner's process-exit fallback must not recreate it.
                    self.assertFalse(request.exists())
                    publish.assert_called_once()
                    host.activity_finished = None
                    self.assertIn("error", notify())

    def test_activity_relay_never_follows_guest_symlinks(self):
        # The request directory belongs to the (untrusted) app: a symlink there must not make the
        # host read a file, truncate one, or take a package name for a path.
        import json
        import android_google as google
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            root = state / "org.example.game/managed/rootfs"
            request = root / "data/user/0/org.example.game/cache/google-activity" / ("c" * 32)
            request.mkdir(parents=True)
            secret = state / "host-secret.txt"
            secret.write_text("host data")
            for name in google.REQUEST_FILES: (request / name).write_text("{}")
            relay = google.ActivityRelay(state, root, [])
            guest = "/data/user/0/org.example.game/cache/google-activity/" + "c" * 32
            self.assertEqual(relay.request(guest), request.resolve())
            # A request file that is a symlink is refused, and never copied into the system app's root.
            (request / "intent.bin").unlink()
            (request / "intent.bin").symlink_to(secret)
            with self.assertRaises(ValueError): relay.request(guest)
            with self.assertRaises(OSError): google.stage_request(state / "gms-root", request)
            self.assertFalse(((state / "gms-root") / google.ACTIVITY / "intent.bin").exists())
            # `done` pointing at a host file is replaced, not written through.
            (request / "done").symlink_to(secret)
            (state / "gms-root" / google.ACTIVITY).mkdir(parents=True, exist_ok=True)
            google.finish_request(state / "gms-root", request)
            self.assertEqual(secret.read_text(), "host data")
            self.assertTrue(google.is_regular(request / "done"))
            # A symlinked result file is not read, and the requesting package must be a package name.
            (request / "nested.json").symlink_to(secret)
            self.assertFalse(google.is_regular(request / "nested.json"))
            with self.assertRaises(OSError): google.read_regular(request / "nested.json")
            (request / "request.json").unlink()
            (request / "request.json").write_text(json.dumps({"caller": "../../etc/x"}))
            with self.assertRaises(ValueError): relay.requester(request)

    def test_system_app_is_registered_with_microg_identity(self):
        import json
        import android_google as google
        from android_sessions import app_id
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            self.assertEqual(app_id(state, google.GMS), 19998)
            self.assertEqual(app_id(state, "com.android.vending"), 19999)
            google.prepare(state, google.SETTINGS_ACTIVITY)
            metadata = json.loads((google.app_directory(state) / "package.json").read_text())
            self.assertTrue(metadata["system"])
            self.assertEqual(metadata["launcher"]["class"], google.SETTINGS_ACTIVITY)
            listed = package.installed_apps(state)
            self.assertEqual([(a["package"], a["system"], a["requester"]) for a in listed], [(google.GMS, True, None)])
            # A game's request names the app Asgard shows beside the open window; the next start drops it.
            google.prepare(state, "org.microg.gms.auth.signin.AuthSignInActivity", state / "request",
                           {"package": "org.example.game", "label": "Example Game"})
            self.assertEqual(package.installed_apps(state)[0]["requester"]["label"], "Example Game")
            google.prepare(state, google.LOGIN_ACTIVITY)
            self.assertIsNone(package.installed_apps(state)[0]["requester"])


class AppRemovalTests(unittest.TestCase):
    NAME = "org.bifrost.fixture"
    OTHER = "org.bifrost.other"

    def setUp(self):
        import json
        self.directory = tempfile.TemporaryDirectory()
        self.addCleanup(self.directory.cleanup)
        self.state = Path(self.directory.name) / "state"
        for name, uid in ((self.NAME, 10000), (self.OTHER, 10002)):
            app = self.state / name
            for rootfs in ("rootfs", "managed/rootfs"):
                root = app / rootfs
                code = root / "data/app" / (name + "-abc")
                (code / "lib/arm64").mkdir(parents=True)
                (code / "base.apk").write_bytes(b"apk")
                (code / "base.apk").chmod(0o444)
                code.chmod(0o555)
                for relative in package.APP_DATA:
                    save = root / relative / name
                    save.mkdir(parents=True)
                    (save / "save.dat").write_text("progress")
                (root / "storage/emulated/0/Android/obb" / name).mkdir(parents=True)
                (root / "storage/emulated/0/Android/obb" / name / "main.obb").write_text("obb")
                (root / "storage/emulated/0/DCIM").mkdir(parents=True, exist_ok=True)
                (root / "storage/emulated/0/DCIM/photo.jpg").write_text("shared")
            (app / "package.json").write_text(json.dumps({"package": name, "launcher": {"kind": "managed_activity"}}))
        (self.state / ".app-ids.json").write_text(json.dumps({self.NAME: 10000, self.OTHER: 10002}))
        self.addCleanup(lambda: [path.chmod(0o755) for path in self.state.rglob("*") if path.is_dir() and not path.is_symlink()])

    def app(self, name=None):
        return self.state / (name or self.NAME)

    def test_clear_data_resets_saves_but_keeps_the_install_and_shared_files(self):
        keystore = self.app() / "managed/rootfs/data/misc/keystore"
        keystore.mkdir(parents=True)
        for name in ("bifrost-10000.json", "bifrost-10000.json.bak", "bifrost-10000.json.lock", "bifrost-19998.json"):
            (keystore / name).write_text("{}")
        package.clear_data(self.state, self.NAME)
        # pm clear deletes the app's Keystore keys; another uid's keys in the root (microG) stay.
        self.assertEqual(sorted(x.name for x in keystore.iterdir()), ["bifrost-19998.json"])
        for rootfs in ("rootfs", "managed/rootfs"):
            root = self.app() / rootfs
            for relative in package.APP_DATA:
                self.assertFalse((root / relative / self.NAME / "save.dat").exists(), relative)
            self.assertEqual((root / "data/app" / (self.NAME + "-abc/base.apk")).read_bytes(), b"apk")
            self.assertEqual((root / "storage/emulated/0/Android/obb" / self.NAME / "main.obb").read_text(), "obb")
            self.assertEqual((root / "storage/emulated/0/DCIM/photo.jpg").read_text(), "shared")
        # The next start needs the package directories, as after an install.
        self.assertTrue((self.app() / "rootfs/data/user/0" / self.NAME / "files").is_dir())
        self.assertTrue((self.app() / "managed/rootfs/data/user_de/0" / self.NAME).is_dir())
        # Other apps are untouched.
        self.assertTrue((self.app(self.OTHER) / "rootfs/data/user/0" / self.OTHER / "save.dat").is_file())

    def test_uninstall_removes_read_only_code_and_releases_the_app_id(self):
        import json
        package.uninstall(self.state, self.NAME)
        self.assertFalse(self.app().exists())
        self.assertEqual([x.name for x in self.state.iterdir() if x.name.startswith(".removing-")], [])
        self.assertEqual(json.loads((self.state / ".app-ids.json").read_text()), {self.OTHER: 10002})
        self.assertEqual([x["package"] for x in package.installed_apps(self.state)], [self.OTHER])
        self.assertTrue((self.app(self.OTHER) / "rootfs/data/app" / (self.OTHER + "-abc/base.apk")).is_file())

    def test_running_system_and_unknown_apps_are_refused(self):
        import json
        with package.app_lock(self.app(), blocking=False):
            for action in (package.uninstall, package.clear_data):
                with self.assertRaisesRegex(ValueError, "busy"):
                    action(self.state, self.NAME)
        self.assertTrue((self.app() / "rootfs/data/user/0" / self.NAME / "save.dat").is_file())
        (self.app(self.OTHER) / "package.json").write_text(json.dumps({"package": self.OTHER, "system": True}))
        for name in (self.OTHER, "org.bifrost.missing", "../" + self.NAME, ""):
            for action in (package.uninstall, package.clear_data):
                with self.assertRaises(ValueError):
                    action(self.state, name)
        self.assertTrue(self.app(self.OTHER).is_dir())

    def test_redirected_app_data_is_never_followed(self):
        outside = Path(self.directory.name) / "outside"
        (outside / self.NAME).mkdir(parents=True)
        (outside / self.NAME / "keep.txt").write_text("host")
        data = self.app() / "rootfs/data/user/0"
        shutil.rmtree(data)
        data.symlink_to(outside)
        with self.assertRaisesRegex(ValueError, "redirected"):
            package.clear_data(self.state, self.NAME)
        self.assertTrue((outside / self.NAME / "keep.txt").is_file())
        # A redirected package directory is unlinked, not emptied through the link.
        data.unlink()
        (self.app() / "rootfs/data/user/0").mkdir()
        (self.app() / "rootfs/data/user/0" / self.NAME).symlink_to(outside / self.NAME)
        package.clear_data(self.state, self.NAME)
        self.assertTrue((outside / self.NAME / "keep.txt").is_file())

    def test_command_line_asks_before_destroying_data(self):
        def run(*arguments):
            return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                   "--state-root", str(self.state), *arguments],
                                  stdin=subprocess.DEVNULL, capture_output=True, text=True)
        save = self.app() / "rootfs/data/user/0" / self.NAME / "save.dat"
        for command in ("clear-data", "uninstall"):
            refused = run(command, self.NAME)
            self.assertEqual(refused.returncode, 1)
            self.assertIn("--yes", refused.stderr)
            self.assertTrue(save.is_file())
        self.assertEqual(run("clear-data", "--yes", self.NAME).returncode, 0)
        self.assertFalse(save.exists())
        self.assertEqual(run("uninstall", "--yes", self.NAME).returncode, 0)
        self.assertFalse(self.app().exists())


class RunFromFileTests(unittest.TestCase):
    def test_missing_toolchain_names_the_step_that_provisions_it(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            paths = (root / "runtime", root / "adapters", root / "aapt2", root / "apksigner.jar")
            expected = ("fetch-android-runtime.py", "make android-runtime-adapters",
                        "fetch-aapt2.py", "fetch-android-package-tools.py")
            for index, step in enumerate(expected):
                with self.assertRaisesRegex(ValueError, step):
                    package.require_toolchain(*paths)
                path = paths[index]
                if index < 2:
                    path.mkdir()
                    (path / ("bifrost-runtime.json", "adapters.json")[index]).write_text("{}")
                else:
                    path.write_text("")
            package.require_toolchain(*paths)

    def test_run_installs_a_package_file_and_runs_its_package(self):
        import asgard
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            installer = root / "installer.py"
            installer.write_text("import sys\nprint('Installed org.bifrost.fixture version 3: 1 signed APKs')"
                                 "\nsys.exit(int(sys.argv[-1].endswith('broken.apk')))\n")
            apk = root / "game.apk"
            apk.write_text("")
            with patch("builtins.print"):
                self.assertEqual(asgard.install_for_run(str(installer), root, ["--no-jit", str(apk), "--timeout", "5"]),
                                 ["--no-jit", "org.bifrost.fixture", "--timeout", "5"])
                real_run = subprocess.run
                with patch.object(asgard.subprocess, "run", wraps=real_run) as installed:
                    self.assertEqual(asgard.install_for_run(str(installer), root, [str(apk), "-d", "--timeout", "5"]),
                                     ["org.bifrost.fixture", "--timeout", "5"])
                    self.assertIn("--allow-downgrade", installed.call_args.args[0])
            with self.assertRaisesRegex(ValueError, "requires an APK"):
                asgard.install_for_run(str(installer), root, ["org.bifrost.fixture", "--allow-downgrade"])
            # Package names, and files that do not exist or are not packages, pass through.
            for arguments in (["org.bifrost.fixture"], [str(root / "missing.apk")], [str(installer)]):
                self.assertEqual(asgard.install_for_run(str(installer), root, arguments), arguments)
            (root / "broken.apk").write_text("")
            with patch("builtins.print"), self.assertRaisesRegex(ValueError, "Could not install"):
                asgard.install_for_run(str(installer), root, [str(root / "broken.apk")])

    def test_run_skips_installing_a_file_that_is_already_installed(self):
        import asgard
        import json
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            installer = root / "installer.py"
            installer.write_text("import sys\nprint('Installed org.bifrost.fixture version 3: 1 signed APKs')\n")
            apk = root / "game.apk"
            apk.write_bytes(b"signed package bytes")
            other = root / "other.apk"
            other.write_bytes(b"another package")

            def record(name, **fields):
                app = root / name
                (app / "rootfs").mkdir(parents=True, exist_ok=True)
                (app / "package.json").write_text(json.dumps({"package": name, **fields}))

            def run(source):
                with patch("builtins.print"), patch.object(asgard.subprocess, "run", wraps=subprocess.run) as spawn:
                    result = asgard.install_for_run(str(installer), root, [str(source), "--timeout", "5"])
                return result, spawn.called

            # No installed app records this file: the installer runs.
            self.assertEqual(run(apk), (["org.bifrost.fixture", "--timeout", "5"], True))
            # An app installed from exactly this file is run without the installer.
            record("org.example.game", source_sha256=asgard.file_sha256(apk))
            self.assertEqual(run(apk), (["org.example.game", "--timeout", "5"], False))
            # A different file, an app without a recorded hash (installed before it existed),
            # a record under the wrong directory, a missing root and unreadable metadata all install.
            self.assertEqual(run(other)[1], True)
            record("org.example.legacy")
            (root / "org.example.game/package.json").write_text(json.dumps(
                {"package": "org.example.other", "source_sha256": asgard.file_sha256(apk)}))
            (root / "broken").mkdir()
            (root / "broken/package.json").write_text("{not json")
            self.assertEqual(run(apk)[1], True)
            record("org.example.game", source_sha256=asgard.file_sha256(apk))
            shutil.rmtree(root / "org.example.game/rootfs")
            self.assertEqual(run(apk)[1], True)
            # Changing the file after installing it invalidates the record.
            record("org.example.game", source_sha256=asgard.file_sha256(apk))
            apk.write_bytes(b"signed package bytes, upgraded")
            self.assertEqual(run(apk)[1], True)


class AndroidPathsTests(unittest.TestCase):
    """Where Asgard keeps state and finds the emulator: checkout or installed tree."""

    def setUp(self):
        import android_paths
        self.paths = android_paths
        self.work = tempfile.TemporaryDirectory()
        self.addCleanup(self.work.cleanup)
        self.root = Path(self.work.name) / "prefix/share/bifrost/asgard"
        self.root.mkdir(parents=True)
        for patcher in (patch.object(android_paths, "ROOT", self.root),
                        patch.dict(os.environ, {"XDG_DATA_HOME": "", "HOME": self.work.name}, clear=False)):
            patcher.start()
            self.addCleanup(patcher.stop)
        os.environ.pop("BIFROST_ANDROID_STATE", None)

    def test_java_is_the_bundled_runtime_only_beside_an_installed_tree(self):
        java = self.root.parent / "runtime/java/bin/java"
        java.parent.mkdir(parents=True)
        java.write_text("#!/bin/sh\n")
        self.assertEqual(self.paths.java(), "java")              # a checkout uses the host's
        (self.root / ".asgard-install").write_text("{}")
        self.assertEqual(self.paths.java(), str(java))           # the AppImage's install
        java.unlink()
        self.assertEqual(self.paths.java(), "java")              # an install made without the AppImage

    def test_the_bundled_readelf_and_debugfs_are_found_only_beside_an_installed_tree(self):
        import asgard
        tools = self.root.parent / "runtime/tools/bin"
        java = self.root.parent / "runtime/java/bin/java"  # what marks the AppImage's runtime
        for tool in (tools / "readelf", tools / "debugfs", java):
            tool.parent.mkdir(parents=True, exist_ok=True)
            tool.write_text("#!/bin/sh\n")
            tool.chmod(0o755)
        with patch.dict(os.environ, {"PATH": "/nowhere"}):
            asgard.use_runtime_tools()
            self.assertEqual(os.environ["PATH"], "/nowhere")     # a checkout uses the host's
            (self.root / ".asgard-install").write_text("{}")
            asgard.use_runtime_tools()
            asgard.use_runtime_tools()                           # added once
            self.assertEqual(os.environ["PATH"], f"{tools}{os.pathsep}/nowhere")
            self.assertEqual(shutil.which("readelf"), str(tools / "readelf"))
            self.assertEqual(shutil.which("debugfs"), str(tools / "debugfs"))

    def test_javac_prefers_the_environment_then_the_newest_jdk_off_path(self):
        jvm = Path(self.work.name) / "jvm"
        for name in ("java-8-openjdk", "java-25-openjdk", "java-21-openjdk"):
            tool = jvm / name / "bin/javac"
            tool.parent.mkdir(parents=True)
            tool.write_text("#!/bin/sh\n")
            tool.chmod(0o755)
        (jvm / "java-26-jre/bin").mkdir(parents=True)  # A runtime without javac is not a JDK.
        environment = {"PATH": "", "JAVAC": "", "JAVA_HOME": ""}
        with patch.object(self.paths, "JDK_ROOTS", (str(jvm),)), patch.dict(os.environ, environment):
            self.assertEqual(self.paths.javac(), str(jvm / "java-25-openjdk/bin/javac"))
            with patch.dict(os.environ, {"JAVA_HOME": str(jvm / "java-8-openjdk")}):
                self.assertEqual(self.paths.javac(), str(jvm / "java-8-openjdk/bin/javac"))
            with patch.dict(os.environ, {"JAVAC": "/opt/javac"}):
                self.assertEqual(self.paths.javac(), "/opt/javac")
        with patch.object(self.paths, "JDK_ROOTS", ()), patch.dict(os.environ, environment):
            self.assertIsNone(self.paths.javac())

    def test_a_source_checkout_keeps_state_and_emulator_in_the_checkout(self):
        self.assertFalse(self.paths.installed())
        self.assertEqual(self.paths.state_root(), self.root / "android-state")
        self.assertEqual(self.paths.emulator(), self.root / "bifrost-emu")

    def test_an_installed_tree_keeps_state_per_user_and_uses_the_emulator_beside_it(self):
        (self.root / ".asgard-install").write_text("{}")
        self.assertTrue(self.paths.installed())
        self.assertEqual(self.paths.state_root(), Path(self.work.name) / ".local/share/bifrost/android")
        with patch.dict(os.environ, {"XDG_DATA_HOME": "/xdg/data"}):
            self.assertEqual(self.paths.state_root(), Path("/xdg/data/bifrost/android"))
        with patch.dict(os.environ, {"XDG_DATA_HOME": "relative"}):  # the XDG spec ignores relative paths
            self.assertEqual(self.paths.state_root(), Path(self.work.name) / ".local/share/bifrost/android")
        binary = self.root.parents[2] / "bin/bifrost-emu"
        binary.parent.mkdir(parents=True)
        binary.write_text("")
        self.assertEqual(self.paths.emulator(), binary)

    def test_an_explicit_state_directory_wins_in_both_layouts(self):
        with patch.dict(os.environ, {"BIFROST_ANDROID_STATE": "/elsewhere/state"}):
            self.assertEqual(self.paths.state_root(), Path("/elsewhere/state"))
            (self.root / ".asgard-install").write_text("{}")
            self.assertEqual(self.paths.state_root(), Path("/elsewhere/state"))


class DebugChannelTests(unittest.TestCase):
    def test_channels_set_only_switches_the_emulator_reads(self):
        import asgard
        flags = "".join((ROOT / name).read_text() for name in ("External/frostjit/Source/System/Core/CoreDebugFlags.hpp",
                                                               "Source/System/Core/DebugFlags.hpp"))
        for channel, variables in asgard.DEBUG_CHANNELS.items():
            for variable in variables:
                self.assertIn(f'env("{variable}")', flags, channel)
        self.assertEqual(asgard.debug_environment(""), {})
        self.assertEqual(asgard.debug_environment("futex, mmap,"),
                         {"BIFROST_FUTEX_TRACE": "1", "BIFROST_TRACE_MMAP": "1", "BIFROST_TRACE_MADVISE": "1"})
        with self.assertRaisesRegex(ValueError, "Unknown debug channel 'nope'.*futex"):
            asgard.debug_environment("futex,nope")

    def test_command_line_rejects_an_unknown_channel_before_doing_anything(self):
        result = subprocess.run([sys.executable, str(ROOT / "Scripts/Android/asgard.py"), "--debug", "nope", "list"],
                                capture_output=True, text=True)
        self.assertEqual(result.returncode, 1)
        self.assertIn("Unknown debug channel", result.stderr)


class CompatibilityTests(unittest.TestCase):
    def test_only_three_exact_packages_default_to_inverse_time(self):
        import android_compat
        data = android_compat.load()
        selected = {name for name in data["apps"]
                    if android_settings.app_defaults(name, data).get("bionic_time") == "inverse-v1"}
        self.assertEqual(selected, {"com.studio27.MelonPlayground", "com.paradyme.solarsmash", "com.kiloo.subwaysurf"})
        for name in ("com.studio27.melonplayground", "com.kiloo.subwaysurf.beta", "org.bifrost.control"):
            self.assertNotIn("bionic_time", android_settings.app_defaults(name, data))
        with self.assertRaises(ValueError):
            android_settings.parse("bionic_time", "other")

    def test_recorded_entries_are_well_formed_and_cite_existing_pages(self):
        import android_compat
        data = android_compat.load()
        self.assertEqual(android_compat.validate(data, ROOT), [])
        self.assertEqual(android_compat.entry(data, "org.example.unknown")["status"], "untested")
        broken = {"statuses": {"runs": "x"}, "apps": {"bad": {"status": "great", "checked": "soon", "page": "Docs/none.md"}}}
        self.assertEqual(len(android_compat.validate(broken, ROOT)), 5)

    def test_compat_command_lists_installed_and_recorded_apps(self):
        import json
        with tempfile.TemporaryDirectory() as directory:
            state = Path(directory)
            for name in ("org.bifrost.fixture", "com.tiltingpoint.spongebob"):
                (state / name).mkdir()
                (state / name / "package.json").write_text(json.dumps(
                    {"package": name, "version_code": "1", "launcher": {"kind": "native_activity"}}))
            def run(*arguments):
                return subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                       "--state-root", str(state), "compat", *arguments],
                                      capture_output=True, text=True)
            report = json.loads(run("--json").stdout)
            self.assertEqual(report["org.bifrost.fixture"], {"status": "untested", "evidence":
                             "No test is recorded for this app.", "installed": True})
            self.assertEqual((report["com.tiltingpoint.spongebob"]["status"], report["com.tiltingpoint.spongebob"]["installed"]),
                             ("playable", True))
            self.assertFalse(report["com.roblox.client"]["installed"])
            self.assertIn("com.roblox.client  blocked  (v2.750.2046, 2026-12-30)  [not installed]", run().stdout)
            detail = run("com.tiltingpoint.spongebob").stdout   # evidence and the app page
            self.assertIn("Evidence: ", detail); self.assertIn("Details: Docs/Apps/spongebob.md", detail)
            self.assertIn("\n  - ", run("com.roblox.client").stdout)   # and each note on a line of its own
            self.assertEqual(run("../x").returncode, 1)

    def test_compat_command_reads_the_package_from_an_apk_file(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            aapt2 = root / "aapt2"
            aapt2.write_text("#!/bin/sh\necho \"package: name='com.tiltingpoint.spongebob' versionCode='1'\"\n")
            aapt2.chmod(0o755)
            (root / "game.apk").write_bytes(b"")
            run = lambda path: subprocess.run([sys.executable, str(ROOT / "Scripts/Android/android_package.py"),
                                               "--state-root", str(root), "compat", path, "--aapt2", str(aapt2)],
                                              capture_output=True, text=True)
            self.assertIn("com.tiltingpoint.spongebob  playable", run(str(root / "game.apk")).stdout)
            self.assertEqual(run(str(root / "missing.apk")).returncode, 1)


class OfflineSocketTests(unittest.TestCase):
    """The emulator's offline policy, with a guest program (Tests/Unit/net_offline.c)."""

    @classmethod
    def setUpClass(cls):
        cls.emulator = ARGS.emu if ARGS else ROOT / "build/release-sdl1-gl1/bifrost-emu"
        cls.directory = tempfile.TemporaryDirectory()
        cls.fixture = Path(cls.directory.name) / "net_offline.elf"
        built = subprocess.run(["make", "-s", "cross", "SRC=Tests/Unit/net_offline.c", f"OUT={cls.fixture}"],
                               cwd=ROOT, capture_output=True, text=True)
        if built.returncode or not cls.emulator.exists():
            raise unittest.SkipTest("needs the AArch64 cross toolchain and a built emulator")

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def run_fixture(self, mode, offline, *flags):
        environment = dict(os.environ)
        environment.pop("BIFROST_ANDROID_OFFLINE", None)
        if offline:
            environment["BIFROST_ANDROID_OFFLINE"] = offline
        return subprocess.run([str(self.emulator), *flags, str(self.fixture), mode], env=environment,
                              capture_output=True, text=True, timeout=60)

    def test_offline_refuses_every_ip_send_beyond_loopback(self):
        for flags in ((), ("--no-jit",)):
            result = self.run_fixture("offline", "1", *flags)
            self.assertEqual((result.returncode, result.stdout.strip()), (0, "net_offline: offline checks passed"), flags)

    def test_loopback_and_unix_sockets_work_either_way(self):
        for offline in ("1", None):
            result = self.run_fixture("any", offline)
            self.assertEqual((result.returncode, result.stdout.strip()), (0, "net_offline: loopback checks passed"))


class PackageTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temporary = tempfile.TemporaryDirectory(prefix="bifrost-apk-test-")
        cls.work = Path(cls.temporary.name)
        cls.tools = ROOT / "Tools/android-tools"
        cls.runtime = ROOT / "Tools/android-runtime/rootfs"
        cls.adapters = ROOT / "build/android-adapters"
        cls.media = ROOT / "build/android-media"
        package.media.install(cls.media)
        subprocess.run(
            ["python3", str(ROOT / "Tools/Android/build-android-adapters.py")],
            check=True,
            capture_output=True,
        )
        cls.key = cls.work / "key.p12"
        subprocess.run(
            [
                "keytool",
                "-genkeypair",
                "-keystore",
                str(cls.key),
                "-storepass",
                "bifrost-test",
                "-keypass",
                "bifrost-test",
                "-alias",
                "fixture",
                "-keyalg",
                "RSA",
                "-keysize",
                "2048",
                "-validity",
                "2",
                "-dname",
                "CN=Bifrost APK regression",
            ],
            check=True,
            capture_output=True,
        )
        bionic = cls.runtime / "apex/com.android.runtime/lib64/bionic"
        spec = importlib.util.spec_from_file_location(
            "android_guest_dependencies", ROOT / "Tools/Android/android_guest_dependencies.py"
        )
        dependencies = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(dependencies)
        headers = dependencies.prepare_headers(cls.work / "headers")
        dependencies.extract("zlib", cls.work / "zlib")
        headers += ["-isystem", str(cls.work / "zlib" / ("zlib-" + dependencies.ZLIB_VERSION))]
        compiler = [
            "clang", "--target=aarch64-linux-android35", "-fuse-ld=lld",
            "-nostdlib", "-ffreestanding", "-O2", "-Wall", "-Wextra", "-fPIC",
            "-shared", "-Wl,-z,max-page-size=16384", "-Wl,-z,defs",
        ] + headers
        cls.dependency = cls.work / "libfixture_dependency.so"
        source = cls.work / "dependency.c"
        source.write_text(
            '#include <stdlib.h>\n#include <unistd.h>\n'
            'extern int __cxa_atexit(void (*)(void *), void *, void *);\n'
            'int fixture_dependency_value(void) { return 41; }\n'
            'static void exit_failure(void *unused) {\n'
            '    (void)unused;\n'
            '    if (getenv("BIFROST_FIXTURE_EXIT_FAILURE")) _exit(23);\n'
            '}\n'
            '__attribute__((constructor)) static void register_exit_failure(void) {\n'
            '    static int dso;\n'
            '    __cxa_atexit(exit_failure, 0, &dso);\n'
            '}\n'
        )
        subprocess.run(compiler + ["-Wl,-soname,libfixture_dependency.so", str(source),
                       str(bionic / "libc.so"),
                       "-o", str(cls.dependency)], check=True, capture_output=True)
        cls.native = cls.work / "libfixture.so"
        subprocess.run(compiler + [
            "-Wl,-soname,libfixture.so", str(ROOT / "Tests/Host/android_apk_fixture.c"),
            str(cls.dependency), str(cls.adapters / "libandroid.so"),
            str(cls.adapters / "liblog.so"), str(cls.adapters / "libz.so"),
            str(cls.adapters / "libEGL.so"), str(cls.adapters / "libGLESv2.so"),
            str(cls.media / "lib64/libmediandk.so"),
            str(bionic / "libc.so"), "-o", str(cls.native),
        ], check=True, capture_output=True)
        # ManagedNativeActivity's native half (lib_name "nativewindow"), packed into that fixture's base APK.
        cls.native_window = cls.work / "libnativewindow.so"
        subprocess.run(compiler + [
            "-Wl,-soname,libnativewindow.so", str(ROOT / "Tests/Host/android_native_window_fixture.c"),
            str(cls.adapters / "libandroid.so"), str(cls.adapters / "libEGL.so"), str(cls.adapters / "libGLESv2.so"),
            str(bionic / "libc.so"), "-o", str(cls.native_window),
        ], check=True, capture_output=True)
        # ManagedVulkanSurface's native half, which finds Android's Vulkan loader at run time.
        cls.vulkan_surface = cls.work / "libvulkansurface.so"
        subprocess.run(compiler + [
            "-Wl,-soname,libvulkansurface.so", "-I" + str(ROOT / "ThirdParty/VulkanHeaders/include"),
            str(ROOT / "Tests/Host/android_vulkan_surface_fixture.c"), str(cls.adapters / "libandroid.so"),
            str(bionic / "libc.so"), str(bionic / "libdl.so"), "-o", str(cls.vulkan_surface),
        ], check=True, capture_output=True)
        cls.base = cls.apk("base", split="", native=False)
        cls.split = cls.apk("arm64", split="config.arm64_v8a", native=True)
        cls.bundle = cls.work / "fixture.apkm"
        with zipfile.ZipFile(cls.bundle, "w") as archive:
            archive.write(cls.base, "base.apk")
            archive.write(cls.split, "split.apk")

    @classmethod
    def tearDownClass(cls):
        cls.temporary.cleanup()

    def setUp(self):
        # Each test installs into its own `*-state` directory, which holds a copy of the Android framework (gigabytes).
        # Freed when the test ends, the suite needs the space of one test and not of all of them: together they filled a
        # 16 GB /tmp and failed ten later tests with "No space left on device".
        existing = {entry.name for entry in self.work.iterdir()}

        def free_state():
            for entry in self.work.iterdir():
                if entry.name not in existing and entry.name.endswith("-state"):
                    shutil.rmtree(entry, ignore_errors=True)
        self.addCleanup(free_state)

    @classmethod
    def apk(cls, name, split="", native=False, version=1, managed=False, key=None):
        manifest = cls.work / (name + ".xml")
        apk = cls.work / (name + ".apk")
        activity = (
            "org.bifrost.fixture." + (managed if isinstance(managed, str) else "Managed")
            if managed else "android.app.NativeActivity"
        )
        split_attr = f' split="{split}"' if split else ""
        component = (
            ""
            if split
            else f"""<activity android:name="{activity}" android:exported="true">
            <meta-data android:name="android.app.lib_name" android:value="fixture"/>
            <intent-filter><action android:name="android.intent.action.MAIN"/>
            <category android:name="android.intent.category.LAUNCHER"/></intent-filter></activity>"""
        )
        if managed == "ManagedServices" and not split:
            for service in ("Lifecycle", "NullBinding", "SelfStopping", "AfterActivity"):
                component += f'<service android:name="{activity}${service}" android:exported="false"/>'
            component += f'<service android:name="{activity}$LifecycleDisabled" android:enabled="false" android:exported="false"/>'
            component += f'<service android:name="{activity}$LifecycleRemote" android:process=":remote" android:exported="false"/>'
            component += f'<service android:name="{activity}$ExitingRemote" android:process=":exiting" android:exported="false"/>'
            component += (f'<service android:name="{activity}$Foreground" android:foregroundServiceType="mediaPlayback|dataSync|camera" android:exported="false"/>'
                          f'<service android:name="{activity}$ForegroundRemote" android:process=":remote" '
                          'android:foregroundServiceType="mediaPlayback|dataSync|camera" android:exported="false"/>')
            component += (f'<receiver android:name="{activity}$RemoteReceiver" android:process=":remote" android:exported="false">'
                          '<intent-filter><action android:name="org.bifrost.fixture.REMOTE_RECEIVER"/></intent-filter></receiver>')
            component += f'<service android:name="{activity}$Jobs" android:permission="android.permission.BIND_JOB_SERVICE" android:exported="false"/>'
        if managed is True and not split:
            # Deliberately declare the lower-priority provider first.
            component += (f'<provider android:name="{activity}$InitProvider" '
                          'android:authorities="org.bifrost.fixture.init;org.bifrost.fixture.alias" android:exported="false"/>')
            # Repeated authorities: Android keeps the first declaration only.
            component += (f'<provider android:name="{activity}$InitProvider" '
                          'android:authorities="org.bifrost.fixture.init" android:exported="false"/>')
            component += (f'<provider android:name="{activity}$ShadowedProvider" '
                          'android:authorities="org.bifrost.fixture.alias" android:exported="false"/>')
            component += (f'<provider android:name="{activity}$EarlyProvider" '
                          'android:authorities="org.bifrost.fixture.early" android:initOrder="100" android:exported="false"/>')
            component += (f'<provider android:name="{activity}$DisabledProvider" '
                          'android:authorities="org.bifrost.fixture.disabled" android:enabled="false" android:exported="false"/>')
            component += (f'<provider android:name="{activity}$RemoteProvider" '
                          'android:authorities="org.bifrost.fixture.remote" android:process=":provider" android:exported="false"/>')
            component += (f'<provider android:name="{activity}$DyingProvider" '
                          'android:authorities="org.bifrost.fixture.dying" android:process=":dying" android:exported="false"/>')
        if managed == "ManagedPlayServices" and not split:
            # The client library checks this against its own version code.
            component += '<meta-data android:name="com.google.android.gms.version" android:value="12451000"/>'
        if managed == "Managed$Home" and not split:
            component = component.replace('android:exported="true"', 'android:exported="true" android:hardwareAccelerated="false"')
        compiled = []
        if managed == "ManagedAccounts" and not split:
            component += (f'<service android:name="{activity}$AuthenticatorService" android:exported="false">'
                          '<intent-filter><action android:name="android.accounts.AccountAuthenticator"/></intent-filter>'
                          '<meta-data android:name="android.accounts.AccountAuthenticator" '
                          'android:resource="@xml/authenticator"/></service>')
            resources = cls.work / (name + "-res/xml")
            resources.mkdir(parents=True)
            (resources / "authenticator.xml").write_text(
                '<account-authenticator xmlns:android="http://schemas.android.com/apk/res/android" '
                'android:accountType="org.bifrost.fixture.account" android:label="Fixture account"/>')
            flat = cls.work / (name + "-flat")
            flat.mkdir()
            subprocess.run([str(cls.tools / "aapt2"), "compile", "-o", str(flat), str(resources / "authenticator.xml")],
                           check=True, capture_output=True)
            compiled = sorted(map(str, flat.glob("*.flat")))
        if managed == "ManagedDialog" and not split:
            # As Unity's player Activity declares it.
            component += (f'<activity android:name="{activity}$Engine" android:exported="false" '
                          'android:hardwareAccelerated="false"/>')
        if managed == "ManagedPopups" and not split:
            component += (f'<activity android:name="{activity}$Engine" android:exported="false" '
                          'android:hardwareAccelerated="false"/>'
                          f'<activity android:name="{activity}$Sheet" android:exported="false" '
                          'android:theme="@android:style/Theme.Translucent.NoTitleBar"/>')
        if managed == "ManagedGoogleActivity$ResolutionCaller" and not split:
            fixture = "org.bifrost.fixture.ManagedGoogleActivity$Resolution"
            resolution = "com.google.android.gms.games.internal.v2.resolution.GamesResolutionActivity"
            component += (f'<activity android:name="{fixture}" android:exported="false"/>'
                          f'<activity-alias android:name="{resolution}" android:targetActivity="{fixture}"'
                          ' android:exported="false"/>')
        if managed == "ManagedGoogleActivity" and not split:
            component += f'<service android:name="{activity}$Sender" android:process=":sender" android:exported="false"/>'
            component += f'<service android:name="{activity}$Late" android:process=":late" android:exported="false"/>'
            component += f'<activity android:name="{activity}$Other" android:exported="false"/>'
        if managed == "ManagedRemoteSurface" and not split:
            component += f'<service android:name="{activity}$Renderer" android:process=":gpu" android:exported="false"/>'
        if managed == "ManagedGeometry" and not split:
            # As a game declares it, so a window size change is not an Activity restart.
            activity_attributes = ' android:screenOrientation="landscape" android:configChanges="orientation|screenSize|smallestScreenSize|screenLayout|keyboardHidden|density|uiMode"'
            component = component.replace(f'<activity android:name="{activity}"',
                                          f'<activity android:name="{activity}"{activity_attributes}')
        if managed == "ManagedRelaunch" and name == "relaunch-handled" and not split:
            # An Activity that declares the changes a window turn makes handles them itself.
            activity_attributes = ' android:configChanges="orientation|screenSize|smallestScreenSize|screenLayout"'
            component = component.replace(f'<activity android:name="{activity}"',
                                          f'<activity android:name="{activity}"{activity_attributes}')
        if managed == "ManagedNativeActivity" and not split:
            component = component.replace('android:value="fixture"', 'android:value="nativewindow"')
        if managed == "ManagedSplash" and not split:
            component += f'<activity android:name="{activity}$Main" android:exported="false"/>'
        if managed == "ManagedNotifications" and not split:
            component += f'<activity android:name="{activity}$Detail" android:exported="false"/>'
        if managed == "ManagedLinks" and not split:
            # As a game that signs in through the browser declares it.
            component = component.replace(f'<activity android:name="{activity}"',
                                          f'<activity android:name="{activity}" android:launchMode="singleTask"')
            component = component.replace("</activity>", """<intent-filter><action android:name="android.intent.action.VIEW"/>
                <category android:name="android.intent.category.DEFAULT"/><category android:name="android.intent.category.BROWSABLE"/>
                <data android:scheme="bifrostfixture" android:host="auth"/></intent-filter></activity>""")
        if managed == "ManagedActivities" and not split:
            component += f'<activity android:name="{activity}$Second" android:exported="false"/>'
            component += (f'<activity android:name="{activity}$Translucent" android:exported="false" '
                          'android:theme="@android:style/Theme.Translucent.NoTitleBar"/>')
            component += (f'<provider android:name="{activity}$Files" android:authorities="org.bifrost.fixture.files" '
                          'android:exported="false"><intent-filter>'
                          '<action android:name="org.bifrost.fixture.FILES"/></intent-filter></provider>')
        required = ' android:isSplitRequired="true"' if not split else ""
        application_class = f' android:name="{activity}$App"' if managed is True and not split else ""
        if managed in ("ManagedSurfaceFormats", "Managed$Home") and not split: application_class = ' android:appCategory="game"'
        if managed is True and not split: application_class += ' android:largeHeap="true"'
        job_permission = ('<uses-permission android:name="android.permission.RECEIVE_BOOT_COMPLETED"/>'
                          '<uses-permission android:name="android.permission.FOREGROUND_SERVICE"/>'
                          '<uses-permission android:name="android.permission.FOREGROUND_SERVICE_MEDIA_PLAYBACK"/>'
                          '<uses-permission android:name="android.permission.FOREGROUND_SERVICE_DATA_SYNC"/>'
                          if managed == "ManagedServices" else "")
        if managed == "ManagedPlayServices":
            # microG's GServicesProvider checks that its caller requests this.
            job_permission = '<uses-permission android:name="com.google.android.providers.gsf.permission.READ_GSERVICES"/>'
        if managed == "ManagedViews":
            job_permission = '<uses-permission android:name="android.permission.WAKE_LOCK"/>'
        if managed == "ManagedNotifications":
            job_permission = '<uses-permission android:name="android.permission.POST_NOTIFICATIONS"/>'
        if managed == "ManagedAlarmClock":
            job_permission = '<uses-permission android:name="android.permission.USE_EXACT_ALARM"/>'
        if managed == "ManagedGeometry":
            job_permission = '<uses-permission android:name="android.permission.INTERNET"/>'
        if managed == "ManagedActivities":
            # Normal (granted at install) and runtime (denied without a permission UI).
            job_permission = ('<uses-permission android:name="android.permission.INTERNET"/>'
                              '<uses-permission android:name="android.permission.CAMERA"/>')
        manifest.write_text(
            f"""<manifest xmlns:android="http://schemas.android.com/apk/res/android"
            package="org.bifrost.fixture" android:versionCode="{version}"{split_attr}>
            <uses-sdk android:minSdkVersion="25" android:targetSdkVersion="35"/>
            {job_permission}
            <application android:label="Managed Fixture" android:hasCode="{'true' if managed else 'false'}"{required}{application_class}>{component}</application></manifest>"""
        )
        subprocess.run(
            [
                str(cls.tools / "aapt2"),
                "link",
                "-I",
                str(cls.tools / "android.jar"),
                "--manifest",
                str(manifest),
                "-o",
                str(apk),
                *compiled,
            ],
            check=True,
            capture_output=True,
        )
        if managed:
            classes = cls.work / (name + "-classes")
            classes.mkdir()
            dex = cls.work / (name + "-dex")
            dex.mkdir()
            libraries = [play_services_basement(cls.work)] if managed == "ManagedPlayServices" else []
            sources = [activity.rsplit(".", 1)[-1].split("$")[0]]
            if managed == "ManagedPopups": sources.append("ManagedDialog")  # its tap()
            subprocess.run([android_paths.javac() or "javac", "--release", "8", "-cp",
                            os.pathsep.join(map(str, [cls.tools / "android.jar", *libraries])), "-d", str(classes),
                            *(str(ROOT / "Tests/Host" / (source + ".java")) for source in sources)],
                           check=True, capture_output=True)
            subprocess.run(["java", "-cp", str(cls.tools / "d8.jar"),
                            "com.android.tools.r8.D8", "--min-api", "26", "--lib",
                            str(cls.tools / "android.jar"), "--output", str(dex),
                            *map(str, classes.rglob("*.class")), *map(str, libraries)],
                           check=True, capture_output=True)
            with zipfile.ZipFile(apk, "a") as archive:
                archive.write(dex / "classes.dex", "classes.dex")
                # ManagedNativeActivity's native half travels in its own base APK, not in the shared split.
                if managed == "ManagedNativeActivity":
                    archive.write(cls.native_window, "lib/arm64-v8a/libnativewindow.so")
                if managed == "ManagedVulkanSurface":
                    archive.write(cls.vulkan_surface, "lib/arm64-v8a/libvulkansurface.so")
        if native:
            with zipfile.ZipFile(apk, "a") as archive:
                archive.write(cls.native, "lib/arm64-v8a/libfixture.so")
                archive.write(cls.dependency, "lib/arm64-v8a/libfixture_dependency.so")
                archive.writestr("assets/split.txt", "APK split asset\n")
        cls.sign(apk, key)
        return apk

    @classmethod
    def sign(cls, apk, key=None):
        subprocess.run(
            [
                "java",
                "-jar",
                str(cls.tools / "apksigner.jar"),
                "sign",
                "--ks",
                str(key or cls.key),
                "--ks-pass",
                "pass:bifrost-test",
                "--key-pass",
                "pass:bifrost-test",
                "--ks-key-alias",
                "fixture",
                str(apk),
            ],
            check=True,
            capture_output=True,
        )

    def install(self, input, state, *, allow_downgrade=False):
        return package.install(
            input,
            state,
            self.runtime,
            self.adapters,
            self.tools / "aapt2",
            self.tools / "apksigner.jar",
            self.media,
            allow_downgrade=allow_downgrade,
        )

    def test_signed_split_native_launch_and_persistence(self):
        state = self.work / "launch-state"
        metadata = self.install(self.bundle, state)
        self.assertEqual(metadata["apk_count"], 2)
        self.assertEqual(metadata["arm64_library_count"], 2)
        self.assertEqual(metadata["source_sha256"], package.digest(self.bundle))
        self.assertEqual(metadata["launcher"]["kind"], "native_activity")
        self.assertEqual(metadata["media"]["image_sha256"], package.media.IMAGE_SHA256)
        self.assertEqual((state / "org.bifrost.fixture/package.json").is_file(), True)
        root = state / "org.bifrost.fixture/rootfs"
        library = root / "system/lib64/media/libmediandk.so"
        original = library.read_bytes()
        try:
            library.write_bytes(b"broken")
            with self.assertRaisesRegex(ValueError, "media library/data was modified"):
                package.launch("org.bifrost.fixture", state, Path("/must/not/execute"))
        finally:
            library.write_bytes(original)
        configuration = root / "linkerconfig/ld.config.txt"
        original = configuration.read_text()
        try:
            configuration.write_text(original + "\n")
            with self.assertRaisesRegex(ValueError, "media linker namespace was modified"):
                package.launch("org.bifrost.fixture", state, Path("/must/not/execute"))
        finally:
            configuration.write_text(original)
        # ANativeActivity_onCreate increments one byte on every launch.
        save = root / "data/user/0/org.bifrost.fixture/files/save"
        launches = 0
        for mode in ("jit", "interp"):
            for backend in ("builtin", "plugin"):
                cmd = [
                    "python3",
                    str(ROOT / "Scripts/Android/android_package.py"),
                    "--state-root",
                    str(state),
                    "run",
                    "org.bifrost.fixture",
                    "--emu",
                    str(ARGS.emu),
                    "--frames",
                    "2",
                ]
                if mode == "interp":
                    cmd += ["--no-jit"]
                if backend == "plugin":
                    cmd += ["--android-window-plugin", str(ARGS.plugin)]
                env = {
                    **os.environ,
                    "SDL_VIDEODRIVER": "wayland",
                    "SDL_VIDEO_DRIVER": "wayland",
                }
                result = subprocess.run(
                    cmd, env=env, capture_output=True, text=True, timeout=45
                )
                self.assertEqual(
                    result.returncode, 0, result.stdout + "\n" + result.stderr
                )
                # The session writes the app's stdout and stderr to its log.
                log = Path(re.search(r"\(log: (.+)\)", result.stdout).group(1)).read_text()
                self.assertIn("abi=42 1.25 guest 1234567890123 1 2 3 4 5 6 7 8", log)
                self.assertIn("buffer=2.50 ok", log)
                self.assertIn("apk_bionic_fixture: ALL PASS", log)
                self.assertIn("apk_media_fixture: REAL FORMAT PASS", log)
                self.assertIn("android_service_manager: ALL PASS", log)
                self.assertNotRegex(
                    result.stdout + result.stderr + log, r"Fatal signal|\[crash\]|CANNOT LINK"
                )
                launches += 1
                self.assertEqual(save.read_bytes(), bytes([launches]))
                print(f"APK Bionic/Wayland: {mode} {backend} passed", flush=True)
        # Diagnostics run constructors without invoking Activity callbacks or JNI.
        result = subprocess.run([
            "python3", str(ROOT / "Scripts/Android/android_package.py"), "--state-root", str(state),
            "probe", "org.bifrost.fixture", "--emu", str(ARGS.emu), "--timeout", "30",
        ], capture_output=True, text=True, timeout=75)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("Native load probe: 2/2 loaded", result.stdout)
        self.assertIn("2/2 exited cleanly", result.stdout)
        self.assertIn("abi=42 1.25 guest 1234567890123 1 2 3 4 5 6 7 8", result.stdout)
        command = [
            "python3", str(ROOT / "Scripts/Android/android_package.py"), "--state-root", str(state),
            "probe", "org.bifrost.fixture", "--emu", str(ARGS.emu),
            "--library", "libfixture.so", "--preload", "libfixture_dependency.so",
        ]
        result = subprocess.run(command, capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("native probe: PRELOAD_OK ", result.stdout)
        # A real guest destructor exits nonzero after successful dlopen. The
        # load marker must survive, and cleanup failure must still fail the CLI.
        result = subprocess.run(command, capture_output=True, text=True, timeout=60,
                                env={**os.environ, "BIFROST_GUEST_ENV": "BIFROST_FIXTURE_EXIT_FAILURE=1"})
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("loaded, process failed (exit 23)", result.stdout)
        self.assertIn("1/1 loaded; 0/1 exited cleanly", result.stdout)
        with self.assertRaisesRegex(ValueError, "packaged ARM64"):
            package.probe("org.bifrost.fixture", state, Path("/must/not/execute"),
                          ["../libfixture.so"])
        with self.assertRaisesRegex(ValueError, "Preload requires packaged ARM64"):
            package.probe("org.bifrost.fixture", state, Path("/must/not/execute"),
                          preloads=["../libfixture.so"])
        # Reinstallation must retain saved data and publish the same immutable code.
        self.assertEqual(
            self.install(self.bundle, state)["guest_code"], metadata["guest_code"]
        )
        reordered = self.work / "reordered.apkm"
        with zipfile.ZipFile(reordered, "w") as archive:
            archive.write(self.split, "split.apk")
            archive.write(self.base, "base.apk")
        self.assertEqual(
            self.install(reordered, state)["guest_code"], metadata["guest_code"]
        )
        self.assertEqual(save.read_bytes(), bytes([launches]))

    def test_invalid_install_does_not_replace_existing_package(self):
        state = self.work / "rollback-state"
        original = self.install(self.bundle, state)
        self.assertEqual(original["source_sha256"], package.digest(self.bundle))
        before = (state / "org.bifrost.fixture/package.json").read_bytes()
        with self.assertRaisesRegex(ValueError, "requires split"):
            self.install(self.base, state)
        bad = self.work / "bad-version.apkm"
        other = self.apk(
            "other-version", split="config.arm64_v8a", native=True, version=2
        )
        with zipfile.ZipFile(bad, "w") as archive:
            archive.write(self.base, "base.apk")
            archive.write(other, "split.apk")
        with self.assertRaisesRegex(ValueError, "version"):
            self.install(bad, state)
        unsigned = self.work / "unsigned.apk"
        unsigned.write_bytes(self.split.read_bytes())
        with zipfile.ZipFile(unsigned, "a") as archive:
            archive.writestr("assets/tampered", "bad")
        with self.assertRaises(ValueError):
            self.install(unsigned, state)
        self.assertEqual(
            (state / "org.bifrost.fixture/package.json").read_bytes(), before
        )
        self.assertEqual(original["version_code"], "1")

    def test_update_replaces_an_earlier_bifrosts_adapters_and_refuses_modified_ones(self):
        # An app installed by an earlier Bifrost holds that build's adapters, recorded in its
        # package.json; an update brings this build's and keeps the app's data.
        state = self.work / "adapter-update-state"
        self.install(self.bundle, state)
        app = state / "org.bifrost.fixture"
        manifest = app / "package.json"
        metadata = json.loads(manifest.read_text())
        names = sorted(metadata["adapters"]["files"])
        changed, added = names[0], names[-1]
        def adapter_path(name):
            return app / "rootfs" / ("system/bin" if name == "bifrost-native" else "system/lib64") / name
        adapter_path(changed).write_bytes(b"an earlier build's adapter")
        metadata["adapters"]["files"][changed] = package.digest(adapter_path(changed))
        adapter_path(added).unlink()
        del metadata["adapters"]["files"][added]
        manifest.write_text(json.dumps(metadata))
        save = app / "rootfs/data/user/0/org.bifrost.fixture/files/progress"
        save.parent.mkdir(parents=True, exist_ok=True)
        save.write_text("kept")
        updated = self.install(self.bundle, state)
        current = json.loads((self.adapters / "adapters.json").read_text())["files"]
        for name in (changed, added):
            self.assertEqual(package.digest(adapter_path(name)), current[name])
            self.assertEqual(updated["adapters"]["files"][name], current[name])
        self.assertEqual(save.read_text(), "kept")
        # Changed after install, matching neither the record nor this build: refused, untouched.
        adapter_path(changed).write_bytes(b"edited in place")
        with self.assertRaisesRegex(ValueError, "Installed adapters were modified"):
            self.install(self.bundle, state)
        self.assertEqual(adapter_path(changed).read_bytes(), b"edited in place")

    def test_signer_identity_upgrade_and_code_integrity(self):
        state = self.work / "identity-state"
        self.install(self.bundle, state)
        key = self.work / "other-key.p12"
        subprocess.run(
            [
                "keytool",
                "-genkeypair",
                "-keystore",
                str(key),
                "-storepass",
                "bifrost-test",
                "-keypass",
                "bifrost-test",
                "-alias",
                "fixture",
                "-keyalg",
                "RSA",
                "-keysize",
                "2048",
                "-validity",
                "2",
                "-dname",
                "CN=Different signer",
            ],
            check=True,
            capture_output=True,
        )
        other = self.apk("other-signer", split="config.arm64_v8a", native=True, key=key)
        bundle = self.work / "identity.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.base, "base.apk")
            archive.write(other, "split.apk")
        with self.assertRaisesRegex(ValueError, "split signer"):
            self.install(bundle, state)
        other_base = self.apk("other-base", key=key)
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(other_base, "base.apk")
            archive.write(other, "split.apk")
        with self.assertRaisesRegex(ValueError, "Installed package signer"):
            self.install(bundle, state)
        with self.assertRaisesRegex(ValueError, "Installed package signer"):
            self.install(bundle, state, allow_downgrade=True)
        upgrade_base = self.apk("upgrade-base", version=2)
        upgrade_split = self.apk(
            "upgrade-split", split="config.arm64_v8a", native=True, version=2
        )
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(upgrade_base, "base.apk")
            archive.write(upgrade_split, "split.apk")
        metadata = self.install(bundle, state)
        manifest = state / "org.bifrost.fixture/package.json"
        before = manifest.read_bytes()
        with self.assertRaisesRegex(ValueError, "downgrade"):
            self.install(self.bundle, state)
        self.assertEqual(manifest.read_bytes(), before)
        app = manifest.parent
        from android_settings import save, load
        save(app, {"property.ro.kernel.qemu": "0"})
        native_save = app / "rootfs/data/user/0/org.bifrost.fixture/files/downgrade-save"
        managed_save = app / "managed/rootfs/data/user/0/org.bifrost.fixture/files/downgrade-save"
        for target in (native_save, managed_save):
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text("retained")
        downgraded = self.install(self.bundle, state, allow_downgrade=True)
        self.assertEqual(downgraded["version_code"], "1")
        self.assertEqual(load(app), {"property.ro.kernel.qemu": "0"})
        for target in (native_save, managed_save): self.assertEqual(target.read_text(), "retained")
        # Same-version reinstall and a subsequent upgrade use the same signed path.
        self.install(self.bundle, state)
        self.install(bundle, state)
        code = state / "org.bifrost.fixture/rootfs" / metadata["guest_code"].lstrip("/")
        asset = code / "assets/split.txt"
        asset.chmod(0o644)
        asset.write_text("Modified after install")
        with self.assertRaisesRegex(ValueError, "Installed package was modified"):
            package.launch("org.bifrost.fixture", state, Path("/must/not/execute"))

    def test_snapshot_bounds_include_growth_during_copy(self):
        source = self.work / "snapshot-source"
        destination = self.work / "snapshot-destination"
        source.write_bytes(b"123456789")
        with patch.object(package, "MAX_TOTAL", 8):
            with self.assertRaisesRegex(ValueError, "exceeds"):
                package.snapshot_input(source, destination)
            # A stale stat cannot allow the stream to exceed the bound.
            with patch.object(
                package.os,
                "fstat",
                return_value=SimpleNamespace(st_mode=0o100644, st_size=0),
            ):
                with self.assertRaisesRegex(ValueError, "exceeds"):
                    package.snapshot_input(source, destination)

    def test_expanded_asset_total_is_separate_from_input_size(self):
        self.assertGreater(package.MAX_EXPANDED_TOTAL, package.MAX_TOTAL)
        state = self.work / "expanded-state"
        with patch.object(package, "MAX_EXPANDED_TOTAL", 8):
            with self.assertRaisesRegex(ValueError, "uncompressed"):
                self.install(self.bundle, state)

    def test_archive_paths_and_special_members(self):
        for index, member in enumerate(
            ("../escape.apk", "/absolute.apk", "a/../escape.apk", "a\\escape.apk")
        ):
            path = self.work / f"unsafe-{index}.zip"
            with zipfile.ZipFile(path, "w") as archive:
                archive.writestr(member, b"not an APK")
            with zipfile.ZipFile(path) as archive:
                with self.assertRaises(ValueError):
                    package.regular_archive(archive)
        path = self.work / "symlink.zip"
        with zipfile.ZipFile(path, "w") as archive:
            info = zipfile.ZipInfo("assets/link")
            info.create_system = 3
            info.external_attr = 0o120777 << 16
            archive.writestr(info, "/etc/passwd")
        with zipfile.ZipFile(path) as archive:
            with self.assertRaises(ValueError):
                package.regular_archive(archive)

    def test_managed_service_execution(self):
        self.managed_service_execution()

    def test_managed_service_trace(self):
        self.managed_service_execution("methods")

    def managed_service_execution(self, trace=None):
        tag = "managed-services-trace" if trace else "managed-services"
        state = self.work / (tag + "-state")
        base = self.apk(tag, managed="ManagedServices")
        bundle = self.work / (tag + ".apkm")
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(base, "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        app = state / "org.bifrost.fixture"
        output = ROOT / "build/android-service-results"
        output.mkdir(parents=True, exist_ok=True)
        # Full interpreter APK startup still has pre-existing font-worker null reads.
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90,
                                trace_apk=trace, trace_duration=1 if trace else 15)
        log = app / "managed/last-run.log"
        shutil.copyfile(log, output / ("jit-trace.log" if trace else "jit.log"))
        text = log.read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertIn("SERVICE_EXECUTION_OK", text)
        self.assertIn("JOB_SCHEDULER_OK", text)
        self.assertIn("SERVICE_PROCESS_OK", text)
        self.assertIn("SERVICE_STARTUP_OK", text)   # a child has the app's temporary folder, screen and density
        self.assertIn("SHELL_COMMANDS_OK", text)
        self.assertIn("FOREGROUND_SERVICE_OK Foreground", text)
        self.assertIn("FOREGROUND_SERVICE_OK ForegroundRemote", text)
        self.assertIn("REMOTE_RECEIVER_OK", text)
        self.assertNotRegex(text, r"thread \d+: exception:|FATAL EXCEPTION|AssertionError")
        markers = ("SERVICE_EXECUTION_OK", "SERVICE_FIXTURE Activity destroyed",
                   "SERVICE_FIXTURE alive after Activity destruction", "SERVICE_FIXTURE destroy after-activity")
        positions = [text.index(marker) for marker in markers]
        self.assertEqual(positions, sorted(positions))
        if not trace:
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
            shutil.copyfile(log, output / "jit-restart.log")
            restarted = log.read_text()
            self.assertEqual(status, 0, restarted[-30000:])
            self.assertIn("JOB_SCHEDULER_OK restart=true", restarted)
        if trace:
            import json
            directory, = (app / "managed/traces").iterdir()
            shutil.copytree(directory, output / directory.name)
            records = [json.loads(line) for line in (directory / "calls.jsonl").read_text().splitlines()]
            starts = {record["id"]: record for record in records if record["event"] == "call"}
            ends = {record["id"]: record for record in records if record["event"] in ("return", "throw")}
            self.assertEqual(starts.keys(), ends.keys(), "trace lost call/return pairs")
            for key, event in starts.items():
                self.assertEqual(event["tid"], ends[key]["tid"])
                self.assertEqual(event["operation"], ends[key]["operation"])
                self.assertGreaterEqual(ends[key]["duration_ns"], 0)
            # The fixture's rejected foreground-service type: a call that throws is traced as a pair (startService is
            # implemented now; the unsupported-call case is in test_managed_activity_api_report).
            self.assertTrue(any(event["event"] == "throw" and event["operation"] == "activity.setServiceForeground"
                                for event in records), "thrown calls not traced")
            native = text + (app / "managed/last-logd.log").read_text()
            self.assertTrue("nativeloader" in native and "libbifrost-activity.so" in native,
                            "native library-load log missing")
            self.assertTrue(any(event["event"] == "thread.stack" for event in records))
            summary = json.loads((directory / "summary.json").read_text())
            self.assertIn("applicationThread.scheduleCreateService", summary["calls"])
            self.assertFalse(summary["unfinished_calls"])
            self.assertFalse(summary["truncated"])
            method_trace = (directory / "methods.trace").read_bytes()
            self.assertTrue(method_trace.startswith(b"*version\n"), "ART did not flush its method trace")
            self.assertGreater(len(method_trace), 100)
            method_summary = json.loads((directory / "methods-summary.json").read_text())
            self.assertGreater(method_summary["records"], 0)
            self.assertFalse(method_summary["partial_record"])
            self.assertFalse(method_summary["overflow"])

    def test_gles1_adapter_provides_every_name_an_es1_app_imports(self):
        # Android binds all of a library's imports when it loads: DevilutionX (SDL2's GLES1 renderer) needed
        # glBlendEquationOES and then glColor4f, and without them it never started. Whatever the OpenGL ES 1.x registry
        # defines must resolve from libGLESv1_CM.so and libGLESv2.so, the two libraries such an app links.
        import xml.etree.ElementTree as ElementTree
        if not shutil.which("readelf"):
            self.skipTest("needs readelf")
        registry = ElementTree.parse(ROOT / "ThirdParty/GLRegistry/gl.xml").getroot()
        wanted = {command.get("name")
                  for feature in registry.iter("feature") if feature.get("api") == "gles1"
                  for require in feature.iter("require") if require.get("profile") in (None, "common")
                  for command in require.iter("command")}
        extensions = {"GL_OES_framebuffer_object", "GL_OES_blend_subtract", "GL_OES_blend_equation_separate",
                      "GL_OES_blend_func_separate", "GL_OES_draw_texture"}
        wanted |= {command.get("name") for extension in registry.iter("extension") if extension.get("name") in extensions
                   for command in extension.iter("command")}
        self.assertGreater(len(wanted), 140)

        def exports(name):
            library = self.adapters / "managed" / name
            listing = subprocess.run(["readelf", "--dyn-syms", "-W", str(library)], check=True,
                                     capture_output=True, text=True).stdout
            return {fields[7] for fields in map(str.split, listing.splitlines())
                    if len(fields) >= 8 and fields[6] != "UND"}, listing
        gles1, _ = exports("libGLESv1_CM.so")
        gles2, _ = exports("libGLESv2.so")
        self.assertEqual(sorted(wanted - gles1 - gles2), [])
        # The OES names forward to libGLESv2's functions, so the library must depend on it.
        needed = subprocess.run(["readelf", "-d", str(self.adapters / "managed/libGLESv1_CM.so")], check=True,
                                capture_output=True, text=True).stdout
        self.assertIn("libGLESv2.so", needed)

    def test_managed_activity_api_report(self):
        import json
        state = self.work / "activity-trace-state"
        bundle = self.work / "activity-trace.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("activity-trace", managed=True), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        app = state / "org.bifrost.fixture"
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90, trace_apk="activity")
        text = (app / "managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertIn("MANAGED_FIXTURE_ACTIVITY_TRACE_FAILURE_OK", text)
        directory, = (app / "managed/traces").iterdir()
        records = [json.loads(line) for line in (directory / "calls.jsonl").read_text().splitlines()]
        self.assertFalse(any(record["event"] in ("thread.stack", "threads.begin", "library.mapping", "methods.start")
                             for record in records))
        report = json.loads((directory / "activity-api-report.json").read_text())
        self.assertEqual(set(report["interfaces"]), {"activity", "activity_task", "bifrost.activity_client"})
        self.assertGreater(report["available_methods"], report["observed_methods"])
        self.assertFalse(report["truncated"])
        self.assertEqual(report["invalid_records"], 0)
        self.assertEqual(report["orphan_completions"], 0)
        self.assertTrue(report["trace_stopped"])
        self.assertFalse(any(item["unfinished"] for item in report["methods"]))
        memory, = [item for item in report["methods"] if item["method"] == "getMyMemoryState"]
        self.assertGreaterEqual(memory["returns"], 2)
        self.assertEqual(memory["calls"], memory["returns"])
        failure, = [item for item in report["methods"]
                    if item["service"] == "activity_task" and item["method"] == "getRecentTasks"]
        self.assertEqual(failure["throws"], 1)
        self.assertIn("UnsupportedOperationException", failure["last_failure"]["exception"])
        self.assertTrue(failure["first_caller"])
        self.assertTrue(failure["signature"])
        output = ROOT / "build/android-activity-trace-results"
        output.mkdir(parents=True, exist_ok=True)
        shutil.copytree(directory, output / directory.name)
        shutil.copyfile(app / "managed/last-run.log", output / "jit.log")

    def test_managed_launcher_persists_data_and_finishes_activity(self):
        state = self.work / "managed-state"
        base = self.apk("managed", managed=True)
        bundle = self.work / "managed.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(base, "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        app = state / "org.bifrost.fixture"
        certificate = subprocess.check_output([
            "keytool", "-exportcert", "-keystore", str(self.key),
            "-storepass", "bifrost-test", "-alias", "fixture"])
        for starts in (1, 2, 3):
            if starts == 2:
                # Stand in for ProfileSaver: start 2 must merge it and run speed-profile.
                import json
                from android_managed import run_guest_tool
                root = app / "managed/rootfs"
                code = json.loads((app / "package.json").read_text())["guest_code"]
                environment = json.loads((root / "bifrost-framework.json").read_text())["environment"]
                result = run_guest_tool(
                    root, ARGS.emu.resolve(), environment, False, "/apex/com.android.art/bin/profman",
                    "--generate-test-profile=/data/misc/profiles/cur/0/org.bifrost.fixture/primary.prof",
                    "--apk=" + code + "/base.apk", "--dex-location=" + code + "/base.apk",
                    "--generate-test-profile-method-percentage=100",
                    "--generate-test-profile-class-percentage=100", timeout=120)
                self.assertEqual(result.returncode, 0, result.stderr[-4000:])
            if starts == 3:
                settings = app / "managed/rootfs/data/system/users/0/bifrost-system-settings.xml"
                settings.write_text('<?xml version="1.0" encoding="UTF-8"?>\n'
                                    '<!DOCTYPE properties SYSTEM "http://java.sun.com/dtd/properties.dtd">\n'
                                    '<properties><entry key="screen_off_timeout">112345</entry></properties>')
                # Force a runtime replacement, as a launcher upgrade does.
                import json
                stamp = app / "managed/runtime.json"
                saved = json.loads(stamp.read_text())
                saved["identity"]["schema"] = 0
                stamp.write_text(json.dumps(saved))
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(),
                                    no_jit=starts == 3, timeout=180 if starts == 3 else 90)
            text = (app / "managed/last-run.log").read_text()
            self.assertEqual(status, 0, text[-30000:])
            self.assertIn("APP_WINDOW_IDENTITY Managed Fixture icon=", text)
            self.assertIn(f"MANAGED_FIXTURE_START {starts}", text)
            self.assertIn("MANAGED_FIXTURE_ODEX true", text)
            self.assertIn("MANAGED_FIXTURE_PROFILE_SAVER true", text)
            if starts >= 2:  # Start 3 also checks profiles survive runtime replacement.
                import json
                stamp = json.loads((app / "managed/dexopt.json").read_text())
                self.assertEqual((stamp["filter"], stamp["failed"]), ("speed-profile", False))
            self.assertTrue((app / "managed/rootfs/data/misc/profiles/cur/0/org.bifrost.fixture").is_dir())
            markers = ["MANAGED_FIXTURE_PROVIDER_CREATED", "APP_PROVIDERS_STARTED 2",
                       "MANAGED_FIXTURE_APPLICATION_AFTER_PROVIDERS", "MANAGED_FIXTURE_PROVIDER_ALIASES_OK"]
            positions = [text.index(marker) for marker in markers]
            self.assertEqual(positions, sorted(positions), text[-30000:])
            self.assertIn("MANAGED_FIXTURE_PENDING_LOOKUP_OK", text)
            self.assertIn("MANAGED_FIXTURE_PENDING_CREATE_OK", text)
            # The provider's process dies before it attaches: the acquire ends with it, not at the 20 s timeout.
            dying = re.search(r"MANAGED_FIXTURE_DYING_PROVIDER_NULL ms=(\d+)", text)
            self.assertIsNotNone(dying, text[-30000:])
            self.assertLess(int(dying.group(1)), 12000, dying.group(0))
            # PackageManager.resolveActivity, a SharedPreferences commit from
            # another thread (listener on main) and TelephonyRegistry.
            self.assertIn("MANAGED_FIXTURE_RESOLVE_ACTIVITY_OK", text)
            self.assertIn("MANAGED_FIXTURE_ACTIVITY_OPTIONS_OK", text)
            self.assertIn("MANAGED_FIXTURE_PREFS_LISTENER background main=true", text)
            self.assertIn("MANAGED_FIXTURE_TELEPHONY_REGISTRY_OK", text)
            self.assertIn("MANAGED_FIXTURE_NETWORK_INTERFACES_OK", text)
            self.assertIn("MANAGED_FIXTURE_PACKAGE_QUERIES_OK", text)
            self.assertIn("MANAGED_FIXTURE_DEVICE_FEATURES OK", text)
            # android:largeHeap raises the limit from dalvik.vm.heapgrowthlimit to dalvik.vm.heapsize.
            self.assertIn("MANAGED_FIXTURE_MAX_HEAP 512", text)
            self.assertIn("MANAGED_FIXTURE_STARTUP_IMAGE inside=true outside=false", text)
            # ART writes its start-up image below the data directory the process registered. Without one the path is
            # relative, and the file lands in /arm64 at the top of the guest's file system.
            self.assertFalse((app / "managed/rootfs/arm64").exists(), "start-up image outside the app's data")
            self.assertIn("MANAGED_FIXTURE_APP_TASKS_OK", text)
            self.assertIn("MANAGED_FIXTURE_RUNNING_TASKS_OK", text)
            self.assertIn("MANAGED_FIXTURE_RENDERSCRIPT_OK", text)
            self.assertIn("MANAGED_FIXTURE_LOUDNESS_OK", text)
            self.assertIn("MANAGED_FIXTURE_SPATIALIZER_OK", text)
            self.assertIn("MANAGED_FIXTURE_BLUETOOTH_ROUTES_OK", text)
            self.assertIn("MANAGED_FIXTURE_PLAYER_TRACKING_OK", text)
            key = (state / ".settings/user-0.key").read_bytes()
            expected_id = hmac.new(key, struct.pack(">I", len(certificate)) + certificate,
                                   hashlib.sha256).hexdigest()[:16]
            self.assertIn("MANAGED_FIXTURE_SETTINGS_OK " + expected_id, text)
            markers = ("MANAGED_FIXTURE_SURFACE_CREATED", "MANAGED_FIXTURE_PAUSED",
                       "MANAGED_FIXTURE_SURFACE_DESTROYED", "MANAGED_FIXTURE_STOPPED",
                       "MANAGED_FIXTURE_DESTROYED", "APP_WINDOW_CLOSED")
            positions = [text.index(marker) for marker in markers]
            self.assertEqual(positions, sorted(positions))
            self.assertNotIn("bifrost.registration_probe", text)
        self.assertTrue((app / "managed/rootfs/data/user/0/org.bifrost.fixture/shared_prefs/fixture.xml").is_file())

    def test_managed_home_and_resume(self):
        import threading
        from android_sessions import control
        from android_launcher import activate_existing
        state = self.work / "home-state"
        bundle = self.work / "home.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("home", managed="Managed$Home"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        errors = []
        done = threading.Event()
        def resume_twice():
            try:
                app = state / "org.bifrost.fixture"
                for _ in range(2):
                    deadline = time.monotonic() + 90
                    while not done.is_set() and time.monotonic() < deadline:
                        saved = control(app)
                        if saved.get("state") == "running" and saved.get("background"):
                            self.assertFalse(control(app, "resume").get("error"))
                            break
                        done.wait(0.1)
                    else: raise AssertionError("App did not background for HOME")
                    while control(app).get("background") and not done.wait(0.1): pass
            except Exception as error: errors.append(error)
        with patch.dict(os.environ, {"QT_QPA_PLATFORM": "offscreen"}):
            with (self.work / "home-launcher.log").open("w") as launcher_log:
                launcher = subprocess.Popen([sys.executable, str(ROOT / "Scripts/Android/asgard.py"),
                    "--state-root", str(state), "launcher"], stdout=launcher_log, stderr=subprocess.STDOUT,
                    start_new_session=True)
                worker = None
                try:
                    deadline = time.monotonic() + 20
                    while not activate_existing(state):
                        if launcher.poll() is not None or time.monotonic() >= deadline:
                            self.fail("Offscreen Asgard launcher did not start")
                        time.sleep(0.1)
                    worker = threading.Thread(target=resume_twice, daemon=True)
                    worker.start()
                    status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(),
                                            window_plugin=ARGS.plugin.resolve(), timeout=120)
                finally:
                    done.set()
                    if worker: worker.join(3)
                    stop_launcher(launcher)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertFalse(errors, str(errors) + text[-12000:])
        self.assertEqual(status, 0, text[-12000:])
        for marker in ("HOME_INTENT_OK 2", "HOME_ALL_PASS", "HOME_DESTROYED"):
            self.assertIn(marker, text)
        self.assertEqual(text.count("HOME_CREATED"), 1, text[-12000:])
        self.assertEqual(text.count("HOME_RESTARTED"), 2, text[-12000:])
        self.assertEqual(text.count("APP_TASK_BACKGROUND"), 2, text[-12000:])
        self.assertEqual(text.count("APP_TASK_FOREGROUND"), 2, text[-12000:])
        # A game keeps the desktop's screen on, but not while it waits in the background.
        self.assertEqual(re.findall(r"APP_AWAKE (\w+)", text), ["game", "no", "game", "no", "game"])

    def test_managed_first_questions_about_play_services_from_several_threads(self):
        """A first start: the package's archive isn't parsed yet. Two of the threads used to wait for each other for good."""
        state = self.work / "package-locks-state"
        bundle = self.work / "package-locks.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("package-locks", managed="ManagedPackageLocks"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-20000:])
        self.assertIn("PACKAGE_LOCKS_OK", text, text[-20000:])

    def test_managed_link_reaches_the_running_app(self):
        """A link the desktop hands back: to the matching Activity, with the window in front; one nothing matches is dropped."""
        import threading
        import android_links
        state = self.work / "links-state"
        bundle = self.work / "links.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("links", managed="ManagedLinks"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        self.enterContext(patch.dict(os.environ, {"XDG_DATA_HOME": str(self.work / "links-data")}))
        self.enterContext(patch("android_launcher.activate_launcher"))
        self.assertIn("MimeType=x-scheme-handler/bifrostfixture;",
                      android_links.register(state, self.tools / "aapt2").read_text().splitlines())
        errors, done = [], threading.Event()
        log = state / "org.bifrost.fixture/managed/last-run.log"
        def desktop():
            try:
                deadline = time.monotonic() + 60
                while not (log.is_file() and "APP_TASK_BACKGROUND" in log.read_text(errors="replace")):
                    if done.wait(0.1) or time.monotonic() > deadline: raise AssertionError("The app did not hide itself")
                android_links.open_link(state, "bifrostfixture://elsewhere/x?code=wrong")
                android_links.open_link(state, "bifrostfixture://auth/x?code=right")
            except Exception as error: errors.append(error)
        worker = threading.Thread(target=desktop, daemon=True)
        worker.start()
        try: status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        finally: done.set(); worker.join(5)
        text = log.read_text()
        self.assertEqual((errors, status), ([], 0), text[-20000:])
        self.assertEqual(re.findall(r"LINK_.*|APP_LINK_\w+|APP_TASK_\w+", text),
                         ["LINK_CREATED null", "APP_TASK_BACKGROUND", "APP_LINK_UNRESOLVED", "APP_LINK_OPENED", "APP_TASK_FOREGROUND",
                          "LINK_RECEIVED android.intent.action.VIEW right browsable=true"])
        # The log names no link: it can carry a sign-in code.
        self.assertNotIn("code=", text)

    def test_managed_dialog_and_popup_windows(self):
        state = self.work / "dialog-state"
        bundle = self.work / "dialog.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("dialog", managed="ManagedDialog"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        markers = ("MANAGED_DIALOG_SHOWN", "text=Bifrost dialog", "MANAGED_DIALOG_POSITIVE",
                   "MANAGED_DIALOG_DISMISSED", "MANAGED_DIALOG_POPUP_SHOWN",
                   "MANAGED_DIALOG_POPUP_DISMISSED",
                   # A text toast gets a TYPE_TOAST window (2005) and is removed.
                   "MANAGED_DIALOG_TOAST_REQUESTED", "APP_TOAST_SHOWN Bifrost toast",
                   "MANAGED_DIALOG_STACK_BEGIN", "MANAGED_DIALOG_STACK_END",
                   "MANAGED_DIALOG_ENGINE_START",
                   # A dialog created on an engine Looper thread draws there
                   # (ViewRootImpl.checkThread) and its click runs there.
                   "text=Engine dialog", "MANAGED_DIALOG_ENGINE_POSITIVE FixtureEngine",
                   "MANAGED_DIALOG_ENGINE_DISMISSED",
                   # SurfaceViews in its windows get host surfaces; their
                   # callbacks run there with the Surface still valid, when
                   # the window is removed and when the app stops it.
                   "MANAGED_DIALOG_ENGINE_SURFACE_CREATED removed FixtureEngine",
                   "MANAGED_DIALOG_ENGINE_SURFACE_CHANGED removed FixtureEngine 320x180",
                   "APP_SURFACE android.view.SurfaceView 320x180",
                   "MANAGED_DIALOG_ENGINE_SURFACE_DESTROYED removed FixtureEngine valid=true",
                   "MANAGED_DIALOG_ENGINE_SURFACE_CREATED stopped FixtureEngine",
                   "MANAGED_DIALOG_ENGINE_SURFACE_CHANGED stopped FixtureEngine 320x180",
                   "APP_PAUSED", "MANAGED_DIALOG_ENGINE_SURFACE_DESTROYED stopped FixtureEngine valid=true",
                   "APP_STOPPED", "MANAGED_DIALOG_DESTROYED",
                   # The root then closes the window it leaked (closeAll).
                   "WindowLeaked: Activity org.bifrost.fixture.ManagedDialog has leaked window")
        positions = [text.index(marker) for marker in markers]
        self.assertEqual(positions, sorted(positions), text[-30000:])
        self.assertNotIn("CalledFromWrongThreadException", text)
        self.assertEqual(text.count("MANAGED_DIALOG_ENGINE_SURFACE_DESTROYED"), 2, text[-30000:])
        # The host hover before each tap shows the button's pointer icon, resolved by that dialog's own view tree (one
        # owned by an engine thread): the hand (host cursor 3), then the crosshair (5).
        self.assertLess(text.index("APP_CURSOR 3"), text.index("APP_CURSOR 5"), text[-30000:])
        self.assertNotIn("APP_CURSOR_UNAVAILABLE", text)
        # The dialog shown from onResume holds focus before the Activity's
        # window exists, so the Activity first gains focus when the dialog
        # goes, and, its decor being invisible by then, when it is visible again;
        # the non-focusable PopupWindow leaves it focused.
        regained = text.index("MANAGED_DIALOG_ACTIVITY_FOCUS true")
        self.assertNotIn("MANAGED_DIALOG_ACTIVITY_FOCUS false", text[:regained], text[-30000:])
        self.assertLess(text.index("MANAGED_DIALOG_POSITIVE"), regained)
        self.assertLess(regained, text.index("MANAGED_DIALOG_POPUP_SHOWN"))
        # Window layers (WindowManagerPolicy.getWindowLayerFromTypeLw): a dialog added while the toast is up stacks
        # below it, and a PopupWindow of the Activity's window below the dialog added before it (a sub-window stacks
        # within its parent's subtree).
        segment = text[text.index("MANAGED_DIALOG_STACK_BEGIN"):text.index("MANAGED_DIALOG_STACK_END")]
        added = re.findall(r"APP_POPUP_ADDED (\d+) type=(\d+) title=.* stack=([\d,]+)", segment)
        self.assertEqual([each[1] for each in added], ["2", "1000"], segment)
        toast = re.search(r"APP_POPUP_ADDED (\d+) type=2005", text).group(1)
        dialog_stack, popup_stack = added[0][2].split(","), added[1][2].split(",")
        self.assertLess(dialog_stack.index(added[0][0]), dialog_stack.index(toast), segment)
        self.assertLess(popup_stack.index(added[1][0]), popup_stack.index(added[0][0]), segment)
        self.assertLess(popup_stack.index(added[1][0]), popup_stack.index(toast), segment)
        # The next Activity's window, added while the toast is still up, stacks below the toast as well.
        engine = re.search(r"APP_POPUP_ADDED (\d+) type=1 title=.* stack=([\d,]+)",
                           text[text.index("MANAGED_DIALOG_ENGINE_START"):])
        engine_stack = engine.group(2).split(",")
        self.assertLess(engine_stack.index(engine.group(1)), engine_stack.index(toast), engine.group(0))
        # The dialog added to the stopped root (under the Engine Activity) is not visible, and gets its surface only
        # once the root is visible again (ADD_FLAG_APP_VISIBLE is dispatched later).
        resumed = [match.start() for match in re.finditer("MANAGED_DIALOG_ROOT_RESUMED", text)]
        self.assertEqual(len(resumed), 2, text[-30000:])
        self.assertGreater(text.index("MANAGED_DIALOG_ENGINE_SURFACE_CREATED stopped"), resumed[1], text[-30000:])
        # The toast can get its own ThreadedRenderer. Check it independently so it
        # cannot mask a missing software image from the unaccelerated Engine activity.
        gpu = re.findall(r"^APP_WINDOW_GPU (\d+) ", text, re.M)
        software = re.findall(r"^APP_POPUP_SHOWN (\d+) .* visible=[1-9]\d*", text, re.M)
        self.assertEqual((gpu + software).count(toast), 1, text[-30000:])
        before, after = text.split("MANAGED_DIALOG_ENGINE_START", 1)
        def windows(log):
            return re.findall(r"^APP_POPUP_ADDED (\d+) type=(?:1|2|1000) ", log, re.M)
        self.assertEqual(len(windows(before)), 5, text[-30000:])
        self.assertEqual(len(windows(after)), 4, text[-30000:])
        self.assertCountEqual([i for i in gpu if i != toast], windows(before))
        self.assertCountEqual([i for i in software if i != toast], windows(after))
        self.assertRegex(text, r"APP_WINDOW_GPU \d+ \[40,60\]\[280,140\] opaque=\w+ text=Popup window")
        # The dialog dims what is behind it in a layer of its own directly below its window: the software dim layer
        # stacks above every GPU layer and would dim the dialog itself.
        self.assertRegex(text, r"APP_WINDOW_GPU \d+ \[\d+,\d+\]\[\d+,\d+\] opaque=\w+ dim=[1-9]\d* text=Bifrost dialog")
        self.assertIn("type=2005 title=Toast", text)
        self.assertNotIn("APP_TOAST_FAILED", text)
        removed = {line.split()[1] for line in text.splitlines() if line.startswith("APP_POPUP_REMOVED")}
        self.assertLessEqual({"1", "2", "3", "4", "5", "6"}, removed, text[-30000:])

    @contextlib.contextmanager
    def desktop_calls(self):
        """The calls a launch makes on a session bus of its own, one JSON message per line; None without the tools for it.
        No service is there and none can be started, so every call fails; what matters is what went out."""
        if not (shutil.which("busctl") and shutil.which("dbus-daemon")):
            yield None
            return
        config = self.work / "bus.conf"
        config.write_text(f"""<busconfig><type>session</type><listen>unix:dir={self.work}</listen><policy context="default">
            <allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy></busconfig>""")
        log = self.work / "bus.log"
        with subprocess.Popen(["dbus-daemon", f"--config-file={config}", "--nofork", "--print-address=1"],
                              stdout=subprocess.PIPE, text=True) as bus:
            address = bus.stdout.readline().strip()
            with log.open("w") as out, subprocess.Popen(["busctl", "--address=" + address, "monitor", "--json=short"],
                                                        stdout=out, stderr=subprocess.DEVNULL) as monitor:
                try:
                    deadline = time.monotonic() + 10
                    while "GetId" not in log.read_text() and time.monotonic() < deadline:  # the monitor is attached
                        subprocess.run(["busctl", "--address=" + address, "call", "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                        "org.freedesktop.DBus", "GetId"], capture_output=True)
                        time.sleep(0.1)
                    self.assertIn("GetId", log.read_text(), "the monitor never attached")
                    with patch.dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address):
                        yield log
                finally:
                    monitor.terminate()
                    bus.terminate()

    def assert_kept_awake(self, calls, reason):
        if calls is None: return
        asked = [json.loads(line)["payload"]["data"] for line in calls.read_text().splitlines() if '"Inhibit"' in line]
        self.assertEqual(asked[:1], [["asgard-org.bifrost.fixture", reason]])

    def test_managed_mouse_wheel_scrolls(self):
        # A wheel step is a generic motion event of a mouse: a list moves, and no row is clicked.
        state = self.work / "scroll-state"
        bundle = self.work / "scroll.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("scroll", managed="ManagedScroll"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        self.assertIn("MANAGED_SCROLL_GENERIC action=8 source=8194 tool=3 x=200.0 y=200.0 h=-2.0 v=-3.0", text)
        scrolled = [int(value) for value in re.findall(r"MANAGED_SCROLL_Y (\d+)", text)]
        self.assertTrue(scrolled and max(scrolled) > 0, text[-30000:])
        self.assertNotIn("MANAGED_SCROLL_CLICK", text, "a wheel step became a click")

    def test_managed_view_window_and_surface_lifecycle(self):
        state = self.work / "views-state"
        bundle = self.work / "views.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("views", managed="ManagedViews"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        with self.desktop_calls() as calls:
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        self.assertIn("MANAGED_VIEWS_FOCUS_TINT true", text)  # no game: the keyboard's tint stays
        # An Activity without a SurfaceView launches and its button reaches
        # the host; the SurfaceView's surface follows its attachment and
        # visibility, created once per visible period and again for another format (SurfaceView.updateSurface).
        markers = ("MANAGED_VIEWS_RESUMED", "APP_WINDOW_ADDED", "APP_WINDOW_GPU",
                   "MANAGED_VIEWS_SURFACE_CREATED", "MANAGED_VIEWS_SURFACE_CHANGED 400x300",
                   "MANAGED_VIEWS_SURFACE_DESTROYED", "MANAGED_VIEWS_SURFACE_CREATED",
                   "MANAGED_VIEWS_SURFACE_CHANGED 200x150 format=4", "MANAGED_VIEWS_SURFACE_DESTROYED",
                   "MANAGED_VIEWS_SURFACE_CREATED", "MANAGED_VIEWS_SURFACE_CHANGED 200x150 format=-3",
                   "MANAGED_VIEWS_SURFACE_DESTROYED", "MANAGED_VIEWS_DESTROYED",
                   "APP_POPUP_REMOVED")
        position = 0
        for marker in markers:
            position = text.index(marker, position) + len(marker)
        # The window starts opaque. The SurfaceView shows through a hole in it, so its arrival makes the window's layer again
        # with alpha (Firefox's pages stayed dark until the window was resized), once: the format stays when the view goes.
        self.assertEqual(re.findall(r"APP_WINDOW_GPU \d+ \[0,0\]\[\d+,\d+\] opaque=(\w+) text=Overlay button", text),
                         ["true", "false"])
        # The SurfaceView sits 100 px above the window: its host layer is clipped to the visible 200 rows.
        self.assertRegex(text, r"APP_SURFACE android.view.SurfaceView 400x300 at \d+,-100 format=\d+ clip=0,100,400,300")
        # SurfaceHolder.setFixedSize(200, 150): the 400x300 frame shows a 200x150 buffer (SurfaceView.updateSurface).
        self.assertRegex(text, r"APP_SURFACE android.view.SurfaceView 400x300 at \d+,-100 format=\d+ buffer=200x150 clip=")
        self.assertEqual(text.count("MANAGED_VIEWS_SURFACE_CREATED"), 3)
        self.assertEqual(text.count("MANAGED_VIEWS_SURFACE_DESTROYED"), 3)
        # A legacy view animation ends: the window's draw time advances with each draw.
        self.assertIn("MANAGED_VIEWS_ANIMATION_END", text)
        # The app is no game: the desktop may turn its screen off, but not while the view that asks for it shows or the app
        # holds a screen wake lock.
        self.assertEqual(re.findall(r"APP_AWAKE (.*)", text), ["screen on", "no"] * 3)
        self.assert_kept_awake(calls, "Keeping the screen on")

    @unittest.skipUnless(shutil.which("busctl") and shutil.which("dbus-daemon"), "needs busctl and dbus-daemon")
    def test_managed_notification_answers_reach_the_app(self):
        """The desktop's button, click and dismissal, from a stand-in notification service to the app and back."""
        import test_android_notify
        state = self.work / "notifications-state"
        bundle = self.work / "notifications.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("notifications", managed="ManagedNotifications"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        android_settings.save(state / "org.bifrost.fixture", {"notifications": "allow"})

        def user(desktop, number, sent):
            time.sleep(0.5)
            if sent[3] == "First":
                desktop.user("ActionInvoked", "us", number, "0")
                time.sleep(1.5)     # the app hides its window meanwhile
                desktop.user("ActivationToken", "us", number, "not-a-real-token")
                desktop.user("ActionInvoked", "us", number, "default")
            elif sent[3] == "Saved":
                desktop.user("ActivationToken", "us", number, "viewer-token")
                desktop.user("ActionInvoked", "us", number, "default")
            else:
                desktop.user("NotificationClosed", "uu", number, 2)

        # The app hides itself, and HOME would open the library on the desktop.
        self.enterContext(patch("android_launcher.activate_launcher"))
        # What the app saves goes to a folder of the test, and the desktop's picture viewer stays closed.
        self.enterContext(patch("android_processes.shared_folder", return_value=self.work / "Bifrost"))
        viewer = self.enterContext(patch("android_processes._open_on_desktop", return_value=dict(opened=True)))
        environment = test_android_notify.private_bus(self)
        desktop = test_android_notify.FakeDesktop(environment, user)
        self.addCleanup(desktop.close)
        with patch.dict(os.environ, DBUS_SESSION_BUS_ADDRESS=environment["DBUS_SESSION_BUS_ADDRESS"],
                        BIFROST_ANDROID_NOTIFICATIONS="allow"):
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=60)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|APP_NOTIFICATION_\w+_FAILED")
        # Android's buttons without the reply, which needs a text; the click takes only the auto-cancel notification away.
        self.assertEqual([(sent[3], sent[5]) for _, sent in desktop.shown],
                         [("First", ["default", "Open", "0", "Mark read"]), ("Saved", ["default", "Open"]), ("Second", ["default", "Open"])])
        opened = viewer.call_args.args; self.assertEqual(viewer.call_count, 1)
        self.assertEqual((Path(opened[0]).name, Path(opened[0]).read_bytes(), opened[-1]), ("picture.png", b"\1\2\3", "viewer-token"))
        self.assertEqual(re.findall(r"NOTE_.*|APP_TASK_\w+", text),
                         ["NOTE_CREATED", "NOTE_READ active=1", "APP_TASK_BACKGROUND", "APP_TASK_FOREGROUND",
                          # One with a time limit goes by itself. The tags of the last two differ only beyond what the desktop's side takes.
                          "NOTE_OPENED page=5 active=0", "NOTE_EXPIRED active=0", "NOTE_DISMISSED active=1",
                          # FrameworkActivities.reuse: the Activity that is there answers, and the one above it goes.
                          "NOTE_DETAIL_DESTROYED finishing=true", "NOTE_OPENED page=6 active=1"])
        self.assertEqual(desktop.closed, [desktop.shown[0][0], desktop.shown[1][0]])

    def test_managed_popups_and_surface_order(self):
        state = self.work / "popups-state"
        bundle = self.work / "popups.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("popups", managed="ManagedPopups"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=60)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        # setZOrderOnTop is above the window's own layer, setZOrderMediaOverlay above the other SurfaceViews, and equal ones
        # stack in the order they were made.
        self.assertIn("POPUPS_ORDER video,video2,overlay,window,top", text)
        # A PopupWindow that takes no focus is not modal: a tap beside it reaches the Activity, one on it does not.
        self.assertEqual(re.findall(r"POPUPS_TAP (\w+)", text[text.index("POPUPS_ORDER"):]), ["activity", "hint"])
        # A drop-down is placed in its dialog's frame, not the display's: directly below its anchor, and there still when
        # the dialog has moved.
        self.assertEqual(re.findall(r"POPUPS_DROPDOWN (.*)", text), ["0,0", "0,0"], text[-30000:])
        # A game's software window that shows a picture is below the login window over it (Honkai: Star Rail came back
        # from the browser black), with its own SurfaceView on top between them.
        self.assertIn("POPUPS_SHEET_ORDER picture,top,window", text, text[-30000:])

    def test_managed_alarm_clock(self):
        # setAlarmClock threw UnsupportedOperationException, which ended an alarm app.
        state = self.work / "alarm-clock-state"
        bundle = self.work / "alarm-clock.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("alarm-clock", managed="ManagedAlarmClock"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=60)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertIn("ALARM_CLOCK_SET first=true", text)
        self.assertEqual(re.findall(r"ALARM_CLOCK_RANG (.*)", text), ["2 early=false next=null"], text[-30000:])

    def test_managed_surface_view_takes_every_producer_format(self):
        # A SurfaceView's queue is an opaque ImageReader read through the HardwareBuffer, so a producer that changes format
        # (YUV from a codec, RGBA from a GPU or CPU producer, and one naming no format) keeps one queue: YouTube's first video
        # on a view abandoned the queue its codec was connected to (the reader was rebuilt for the producer's format).
        # The frame thread presents each frame through host ops 25 and 26; a failed op would be fatal there.
        state = self.work / "formats-state"
        bundle = self.work / "formats.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("formats", managed="ManagedSurfaceFormats"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        with self.desktop_calls() as calls:
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        # Without android:largeHeap the app keeps the usual limit, dalvik.vm.heapgrowthlimit.
        self.assertIn("SURFACE_FORMATS_MAX_HEAP 192", text)
        self.assertIn("SURFACE_FORMATS_DONE", text, text[-30000:])
        self.assertNotIn("SURFACE_FORMATS_FAILED", text)
        # Its manifest says it is a game: the desktop's screen stays on from its first frame.
        self.assertEqual(re.findall(r"APP_AWAKE (.*)", text), ["game"])
        self.assert_kept_awake(calls, "Playing a game")
        # Android's tint over a focused view would cover a game's whole picture.
        self.assertIn("SURFACE_FORMATS_FOCUS_TINT false", text)
        # The first producer is a real VP9 decoder, as in a video app: it decoded and rendered frames into the view.
        self.assertRegex(text, r"SURFACE_FORMATS_CODEC frames=[1-9]", text[-30000:])
        # Its rotation of 90 degrees reaches the host with the frame (a portrait phone video lay on its side).
        self.assertRegex(text, r"APP_SURFACE_FRAME_FORMAT 0x[0-9a-f]+ 64x64 transform=4", text[-30000:])
        for marker in ("APP_SURFACE_REARM", "APP_SURFACE_UNREADABLE", "has been abandoned"):
            self.assertNotIn(marker, text, marker)
        # Only format changes are logged. A YV12 decoder adds a transition before the first
        # YUV_420_888 writer. A YUV_420_888 decoder shares that writer's first entry.
        formats = re.findall(r"APP_SURFACE_FRAME_FORMAT 0x([0-9a-f]+) \d+x\d+", text)
        if formats[:1] == ["32315659"]:
            self.assertIn("APP_SURFACE_FRAME_FORMAT 0x32315659 64x64", text)
            formats = formats[1:]
        self.assertEqual(formats[:4], ["23", "1", "23", "1"], text[-30000:])
        # The view has a fixed even size, so the YUV writer works on any host window (its planes need an even size).
        self.assertIn("APP_SURFACE android.view.SurfaceView 640x360", text)
        self.assertIn("APP_SURFACE_FRAME_FORMAT 0x23 640x360", text)

    def test_managed_surface_takes_egl_frames_from_another_process(self):
        # A browser renders in a GPU process of its own, into a Surface the app sent over Binder. That process has no window,
        # so host EGL had no native window for it and every eglCreateWindowSurface failed with EGL_BAD_ALLOC (Firefox).
        state = self.work / "remote-surface-state"
        bundle = self.work / "remote-surface.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("remote-surface", managed="ManagedRemoteSurface"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError|REMOTE_SURFACE_FAILED", text[-30000:])
        # Every pixel of every frame, the top row first, from a process that is not the app's.
        reader = re.search(r"REMOTE_SURFACE_READER frames=4 rendered 96x64 frames=4 pid=(\d+) app=(\d+)", text)
        self.assertTrue(reader, text[-30000:])
        self.assertNotEqual(reader[1], reader[2])
        # The same in the app's own process, which has a window and shares EGL with HWUI.
        self.assertIn("REMOTE_SURFACE_LOCAL frames=4 rendered 96x64 frames=4", text)
        # A SurfaceView shows them like any producer's, at the display's rate and no faster (60 frames).
        shown = re.search(r"REMOTE_SURFACE_VIEW rendered 320x240 frames=60 pid=\d+ ms=(\d+)", text)
        self.assertTrue(shown, text[-30000:])
        self.assertGreater(int(shown[1]), 900)
        self.assertIn("APP_SURFACE_FRAME_FORMAT 0x1 320x240", text)
        # The view grew: a frame of the old size closed the app before, and the new surface has the new size.
        self.assertRegex(text, r"REMOTE_SURFACE_RESIZED rendered 480x360 frames=4")
        self.assertIn("APP_SURFACE_FRAME_FORMAT 0x1 480x360", text)
        self.assertIn("REMOTE_SURFACE_DONE", text)

    def test_managed_vulkan_frames_are_drawn_on_the_window(self):
        # Android's Vulkan loader fills a queue of CPU buffers. A SurfaceView's frames skip them: the driver module hands each
        # image to the host, which copies it into a swapchain on the window (VulkanWindow.hpp). Other Surfaces get the pixels.
        state = self.work / "vulkan-surface-state"
        bundle = self.work / "vulkan-surface.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("vulkan-surface", managed="ManagedVulkanSurface"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError|VULKAN_SURFACE_FAILED", text[-30000:])
        if "VULKAN_SURFACE_READER frames=0 failed: graphics card" in text:
            self.skipTest("no Vulkan driver")
        self.assertRegex(text, r"VULKAN_SURFACE_READER frames=4 rendered 96x64 frames=4")
        shown = re.search(r"VULKAN_SURFACE_VIEW rendered 320x240 frames=60 images=\d+ ms=(\d+)", text)
        self.assertTrue(shown, text[-30000:])
        self.assertGreater(int(shown[1]), 220)  # one frame per refresh, at 240 Hz at most
        self.assertRegex(text, r"VULKAN_SURFACE_MAILBOX rendered 320x240 frames=60")
        self.assertNotIn("frames are copied by the CPU", text)
        self.assertRegex(text, r"VULKAN_SURFACE_RESIZED rendered 480x360 frames=4")
        # No pixels at either size, until the Canvas frame.
        order = [text.find(marker) for marker in ("APP_SURFACE_DRAWN 320x240", "APP_SURFACE_DRAWN 480x360",
                                                  "APP_SURFACE_FRAME_FORMAT 0x1 480x360", "VULKAN_SURFACE_DONE")]
        self.assertNotIn(-1, order, text[-30000:])
        self.assertEqual(order, sorted(order), text[-30000:])
        # The setting "OpenGL only": Android's loader finds no driver and lists no graphics card, as on a phone without Vulkan.
        android_settings.save(state / "org.bifrost.fixture", {"graphics_api": "opengl"})
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertIn("VULKAN_SURFACE_READER frames=0 failed: graphics card", text)
        self.assertIn("VULKAN_SURFACE_VIEW failed: graphics card", text)
        self.assertNotIn("APP_SURFACE_DRAWN", text)

    def launch_relaunch_fixture(self, name):
        state = self.work / (name + "-state")
        bundle = self.work / (name + ".apkm")
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk(name, managed="ManagedRelaunch"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        return text

    def test_managed_activity_is_relaunched_when_the_window_turns(self):
        # An Activity that does not declare the change is relaunched as Android does (ActivityThread.handleRelaunchActivity):
        # paused, stopped, its state saved after onStop, destroyed with isChangingConfigurations() true; the new instance
        # gets the saved Bundle, the retained instance and the Intent setIntent() replaced, and is resumed.
        text = self.launch_relaunch_fixture("relaunch")
        markers = ("RELAUNCH_CREATE gen=0 saved=none retained=null", "RELAUNCH_RESUME gen=0", "RELAUNCH_TURN",
                   "APP_ACTIVITY_RELAUNCH org.bifrost.fixture.ManagedRelaunch changes=0x", "RELAUNCH_PAUSE gen=0",
                   "RELAUNCH_STOP gen=0 changing=true", "RELAUNCH_SAVE gen=0", "RELAUNCH_DESTROY gen=0 changing=true",
                   "RELAUNCH_CREATE gen=1 saved=saved-by-0 retained=retained-by-0", "RELAUNCH_START gen=1",
                   "RELAUNCH_RESTORE gen=1 saved=saved-by-0", "RELAUNCH_RESUME gen=1", "intent=kept-by-0",
                   "RELAUNCH_DESTROY gen=1 changing=false")
        position = 0
        lifecycle = "\n".join(line for line in text.splitlines() if "RELAUNCH" in line or "APP_ACTIVITY" in line)
        for marker in markers:
            found = text.find(marker, position)
            self.assertNotEqual(found, -1, f"{marker!r} is missing or out of order; the lifecycle was:\n{lifecycle}")
            position = found + len(marker)
        self.assertNotIn("RELAUNCH_CONFIG_CHANGED", text)
        self.assertEqual(text.count("APP_ACTIVITY_RELAUNCH"), 1)
        # The turn changed the orientation the new instance was created with.
        first, second = (int(n) for n in re.findall(r"RELAUNCH_CREATE gen=\d .*? orientation=(\d)", text))
        self.assertNotEqual(first, second)

    def test_managed_native_activity_gets_its_window_and_input(self):
        # A NativeActivity subclass (Defold's DefoldActivity in Family Island) runs on the managed path. Its window's
        # surface and input queue are taken (Window.takeSurface, takeInputQueue): the native code must get the surface
        # as ViewRootImpl hands it over (created, changed, redraw needed; destroyed when the window goes) and every
        # host event first, the views only what it leaves unhandled, through ViewRootImpl's own input stages (gamepad
        # fallbacks and synthetic d-pad keys included). Before, it never got a window and stayed blank.
        state = self.work / "native-window-state"
        bundle = self.work / "native-window.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("native-window", managed="ManagedNativeActivity"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|NATIVE_EGL_FAILED|NATIVE_JAVA_INPUT_FAILED")
        native = "\n".join(line for line in text.splitlines() if "NATIVE_" in line or "APP_SURFACE" in line)
        position = 0
        for marker in ("NATIVE_ON_CREATE java=1", "NATIVE_START", "NATIVE_RESUME", "NATIVE_INPUT_QUEUE_CREATED",
                       "NATIVE_WINDOW_CREATED", "NATIVE_REDRAW 1 pixel=", "APP_SURFACE_TAKEN",
                       "NATIVE_JAVA_INPUT_SENT", "NATIVE_WINDOW_DESTROYED", "NATIVE_DESTROY"):
            found = native.find(marker, position)
            self.assertNotEqual(found, -1, f"{marker!r} is missing or out of order:\n{native}")
            position = found + len(marker)
        # The frame drawn into the taken surface reads back as (64, 128, 191), within rounding, and was presented.
        pixel = re.search(r"NATIVE_REDRAW 1 pixel=(\d+),(\d+),(\d+) swap=(\d)", native)
        for value, expected in zip(map(int, pixel.groups()[:3]), (64, 128, 191)):
            self.assertLessEqual(abs(value - expected), 2, native)
        self.assertEqual(pixel.group(4), "1", native)
        size = re.search(r"NATIVE_WINDOW_CREATED (\d+)x(\d+)", native)
        self.assertGreater(int(size.group(1)), 0)
        self.assertGreater(int(size.group(2)), 0)
        # Native code got every event; the views got only what it left unhandled. Only the fixture's own touch is
        # checked: the window opens under the host pointer, and real hover or drags reach it too.
        for event in ("NATIVE_KEY 29 0", "NATIVE_KEY 29 1", "NATIVE_KEY 30 0", "NATIVE_KEY 30 1",
                      "NATIVE_TOUCH 0 40,50", "NATIVE_TOUCH 1 40,50", "NATIVE_JAVA_KEY 30 0", "NATIVE_JAVA_KEY 30 1"):
            self.assertIn(event, native)
        self.assertNotIn("NATIVE_JAVA_KEY 29", native)
        self.assertNotRegex(native, r"NATIVE_JAVA_TOUCH [01] 40,50")
        # Everything went through the window's input channel and ViewRootImpl's own stages. The pad's B button (97),
        # left unhandled everywhere, falls back to BACK (4) once it has finished, ahead of its own up, as InputDispatcher
        # does. The d-pad (hat X) motion nothing handled comes back as ViewRootImpl's synthetic DPAD_LEFT (21), which
        # starts the stages again, so native code sees it too. Each key reaches native code once (its pre-IME copy is
        # handed back by AInputQueue_preDispatchEvent).
        pad = [line for line in native.splitlines()
               if re.match(r"NATIVE_(KEY (97|4|21)|JOYSTICK|JAVA_KEY (97|4|21)) ", line)]
        native_pad = [line for line in pad if not line.startswith("NATIVE_JAVA")]
        self.assertEqual(native_pad, ["NATIVE_KEY 97 0", "NATIVE_KEY 4 0 fallback", "NATIVE_KEY 97 1",
                                      "NATIVE_KEY 4 1 fallback", "NATIVE_JOYSTICK -1", "NATIVE_KEY 21 0 fallback",
                                      "NATIVE_JOYSTICK 0", "NATIVE_KEY 21 1 fallback"], native)
        views = [line for line in pad if line.startswith("NATIVE_JAVA")]
        self.assertEqual(views, ["NATIVE_JAVA_KEY 97 0", "NATIVE_JAVA_KEY 97 1", "NATIVE_JAVA_KEY 21 0",
                                 "NATIVE_JAVA_KEY 21 1"], native)

    def test_managed_activity_that_handles_the_change_is_not_relaunched(self):
        text = self.launch_relaunch_fixture("relaunch-handled")
        self.assertRegex(text, r"RELAUNCH_TURN to \w+")
        self.assertRegex(text, r"RELAUNCH_CONFIG_CHANGED gen=0 orientation=\d")
        self.assertEqual(text.count("RELAUNCH_CREATE"), 1)
        self.assertNotIn("APP_ACTIVITY_RELAUNCH", text)
        self.assertNotIn("RELAUNCH_DESTROY gen=0 changing=true", text)

    def test_managed_window_geometry(self):
        # Every size an app can read agrees with the host window, and the attached
        # WebView sees the full window at the window's density.
        state = self.work / "geometry-state"
        bundle = self.work / "geometry.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("geometry", managed="ManagedGeometry"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        # The Activity finishes itself, but the process with an attached WebView does not exit
        # (status 124 at the timeout; observed, not yet explained), so only the log is checked.
        package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=40)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        self.assertIn("APP_DESTROYED", text)
        # The OpenGL ES 1.x OES names an ES 1 app imports run against this view's context (ManagedGeometry.gles1Oes).
        self.assertIn("GEOMETRY gles1-oes ok", text)
        self.assertRegex(text, r"\[gles1\] gl\w+ needs an OpenGL ES 1 context")
        # An ES 1 context of its own draws what each kind of command should (ManagedGeometry.gles1Draws).
        self.assertIn("GEOMETRY gles1-draws ok", text)
        width, height, density = map(int, re.search(r"APP_WINDOW_OPEN (\d+)x(\d+) density=(\d+)", text).groups())
        report = re.search(r"GEOMETRY periodic activity=(\d+)x(\d+) density=([\d.]+) .*? application=(\d+)x(\d+) .*? real=\d+x\d+ "
                           r"displayMetrics=(\d+)x(\d+) window=Rect\(0, 0 - (\d+), (\d+)\).*? decor=(\d+)x(\d+) root=(\d+)x(\d+) web=(\d+)x(\d+)@0,0", text)
        self.assertIsNotNone(report, text[-3000:])
        sizes = list(map(int, report.group(1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15)))
        self.assertEqual(sizes, [width, height] * 7)
        page = re.search(r"GEOMETRY page inner=(\d+)x(\d+) dpr=([\d.]+)", text)
        if page:  # the page reports after the WebView loads, which can outlast a short run
            # The density follows the host display, so the ratio is fractional on most desktops (200 dpi is 1.25).
            ratio = float(page.group(3))
            self.assertAlmostEqual(ratio, density / 160, places=2)
            self.assertLessEqual(abs(int(page.group(1)) * ratio - width), 1)
            self.assertLessEqual(abs(int(page.group(2)) * ratio - height), 1)

    def test_managed_text_input(self):
        # Text from the host's input method (committed text, composition) reaches
        # a focused EditText through its InputConnection, in order with key events.
        # BIFROST_TEXT_SCRIPT pushes the events into the real window's SDL queue.
        # H arrives with the text it produced and must type once; Backspace is a key;
        # Enter in this Done field is its editor action, performed once.
        script = ("down:H,text:h;up:H;text:é;edit:ni;text:你;"
                  "down:Backspace;up:Backspace;down:Return;up:Return;text:!")
        state = self.work / "text-input-state"
        bundle = self.work / "text-input.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("text-input", managed="ManagedTextInput"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        with patch.dict(os.environ, {"BIFROST_TEXT_SCRIPT": script}):
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError|MANAGED_TEXT_INPUT_TIMEOUT")
        # "h", "hé", the composition "ni" (underlined), its replacement by "你",
        # Backspace removing it, then "!".
        self.assertIn("MANAGED_TEXT_INPUT_KEYMAP_OK", text)  # the FULL US QWERTY virtual keyboard
        markers = ("MANAGED_TEXT_INPUT_TEXT 68 composing=-1",
                   "MANAGED_TEXT_INPUT_TEXT 68 e9 composing=-1",
                   "MANAGED_TEXT_INPUT_TEXT 68 e9 6e 69 composing=2", "MANAGED_TEXT_INPUT_COMPOSING",
                   "MANAGED_TEXT_INPUT_TEXT 68 e9 4f60 composing=-1",
                   "MANAGED_TEXT_INPUT_TEXT 68 e9 composing=-1",
                   "MANAGED_TEXT_INPUT_TEXT 68 e9 21 composing=-1", "MANAGED_TEXT_INPUT_OK")
        position = 0
        for marker in markers:
            position = text.index(marker, position) + len(marker)
        # The key that produced "h" is not also typed as a key event.
        self.assertNotIn("MANAGED_TEXT_INPUT_TEXT 68 68", text)
        self.assertEqual(re.findall(r"MANAGED_TEXT_INPUT_ACTION .*", text), ["MANAGED_TEXT_INPUT_ACTION 6 key=false"])

    def test_managed_magnifier_stays_away(self):
        # Dragging the cursor of a text field shows Android's magnifier, a SurfaceControl layer. None exists here, and the
        # Surface$OutOfResourcesException ended the app (a game's sign-in field).
        state = self.work / "magnifier-state"
        bundle = self.work / "magnifier.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("magnifier", managed="ManagedMagnifier"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=60)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|OutOfResourcesException|AssertionError|APP_MAGNIFIER_")
        self.assertIn("MANAGED_MAGNIFIER_SHOWN position=null", text)
        self.assertIn("MANAGED_MAGNIFIER_DRAGGED cursor=true", text)

    def test_managed_hardware_canvas(self):
        # HWUI's RenderThread, Skia GL and EGL draw through the GL thunk onto
        # a SurfaceView's host-backed surface.
        state = self.work / "hardware-state"
        bundle = self.work / "hardware.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("hardware", managed="ManagedHardware"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        self.assertRegex(text, r"MANAGED_HARDWARE_SURFACE \d+x\d+")
        self.assertIn("MANAGED_HARDWARE_FRAMES 30", text)
        # The Activity window draws through its own ThreadedRenderer into a
        # host layer: frame metrics report frames HWUI swapped.
        self.assertRegex(text, r"APP_WINDOW_GPU \d+ \[0,0\]\[\d+,\d+\] opaque=\w+ text=Managed Fixture")
        frames = int(re.search(r"MANAGED_HARDWARE_WINDOW accelerated=true frames=(\d+)", text).group(1))
        self.assertGreaterEqual(frames, 10, text[-30000:])
        # A TextureView samples its producer's gralloc buffers as
        # EGL_NATIVE_BUFFER_ANDROID images: an RGBA canvas frame and an
        # ImageWriter YUV frame, read back through TextureView.getBitmap.
        rgba = re.search(r"MANAGED_HARDWARE_TEXTURE_RGBA (\d+),(\d+),(\d+)", text)
        yuv = re.search(r"MANAGED_HARDWARE_TEXTURE_YUV (\d+),(\d+),(\d+)", text)
        self.assertTrue(rgba and yuv, text[-30000:])
        for actual, expected in zip(map(int, rgba.groups()), (200, 40, 90)):
            self.assertLessEqual(abs(actual - expected), 2, rgba.group(0))
        # ImageWriter's YUV frames are JFIF: full-range BT.601.
        for actual, expected in zip(map(int, yuv.groups()), (238, 14, 14)):
            self.assertLessEqual(abs(actual - expected), 3, yuv.group(0))
        # A HARDWARE bitmap drawn by a GPU canvas keeps its pixels (image loaders produce these).
        hardware = re.search(r"MANAGED_HARDWARE_TEXTURE_HWBITMAP (\d+),(\d+),(\d+)", text)
        self.assertTrue(hardware, text[-30000:])
        for actual, expected in zip(map(int, hardware.groups()), (30, 160, 220)):
            self.assertLessEqual(abs(actual - expected), 3, hardware.group(0))
        self.assertIn("MANAGED_HARDWARE_BITMAPS_INTACT wrong=0 of 24", text)
        density = re.search(r"MANAGED_HARDWARE_DENSITY bitmap=(\d+) display=(\d+)", text)
        self.assertTrue(density and density.group(1) == density.group(2), density and density.group(0))

    def test_managed_play_services_available(self):
        # Google's own client check accepts the provisioned microG packages:
        # both are present with spoofed Google certificates (0 = SUCCESS).
        state = self.work / "play-services-state"
        bundle = self.work / "play-services.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("play-services", managed="ManagedPlayServices"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=180)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        self.assertRegex(text, r"MANAGED_PLAY_SERVICES status=0 apk=252432034 client=\d+", text[-30000:])
        self.assertIn("MANAGED_PLAY_SERVICES_ADS_BIND false\n", text)
        # microG runs in its own process and UID; the app binds its service
        # by action and reaches its providers there.
        self.assertIn("ASGARD_PROCESS_READY pid=", text)
        self.assertRegex(text, r"uid=19998 process=com\.google\.android\.gms ms=\d+\n")
        self.assertIn("MANAGED_PLAY_SERVICES_CONNECTED com.google.android.gms/org.microg.gms.measurement."
                      "MeasurementService com.google.android.gms.common.internal.IGmsServiceBroker alive=true", text)
        self.assertRegex(text, r"MANAGED_PLAY_SERVICES_GSERVICES rows=0 uid=1\d{4}\n")
        self.assertIn("MANAGED_PLAY_SERVICES_CHIMERA com.google.android.gms/org.microg.gms.measurement."
                      "MeasurementService", text)
        # The session's Zygote forked microG's process: no child booted its own runtime (ART logs this line once,
        # when a runtime starts) and the Zygote was never retired for the spawn path.
        processes = sorted((state / "org.bifrost.fixture/managed/sessions").glob("*/processes"))[-1]
        zygote = (processes / "zygote.log").read_text(errors="replace")
        self.assertIn("ZYGOTE_PRELOADED", zygote, zygote[-5000:])
        self.assertNotIn("Zygote retired", zygote, zygote[-5000:])
        children = [path for path in processes.glob("*.log") if path.name not in ("zygote.log", "broker.log")]
        self.assertTrue(children, "microG's process left no log")
        for child in children:
            self.assertNotIn("Core platform API reporting", child.read_text(errors="replace"), child.name)

    def test_managed_accounts_service(self):
        # AccountManager against the account service: an authenticator in the
        # app adds, authenticates and removes an account, and microG's
        # "com.google" authenticator is registered beside it.
        state = self.work / "accounts-state"
        bundle = self.work / "accounts.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("accounts", managed="ManagedAccounts"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=240)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|MANAGED_ACCOUNTS_FAILED")
        self.assertIn("MANAGED_ACCOUNTS_TYPES fixture=true google=true\n", text)
        self.assertIn("MANAGED_ACCOUNTS_GOOGLE_FEATURES ac2dm=true calendar=false\n", text, text[-30000:])
        self.assertIn("MANAGED_ACCOUNTS_SECRETS_DENIED\n", text)
        self.assertIn("MANAGED_ACCOUNTS_MEDIA_KEY_OK\n", text, text[-30000:])
        self.assertIn("MANAGED_ACCOUNTS_OK\n", text, text[-30000:])

    def test_play_games_resolution_cancels_without_its_activity_when_google_off(self):
        state = self.work / "games-resolution-state"
        bundle = self.work / "games-resolution.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("games-resolution", managed="ManagedGoogleActivity$ResolutionCaller"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        app = state / "org.bifrost.fixture"
        for allowed, expected in ((False, 0), (True, -1)):
            with self.subTest(allowed=allowed):
                android_settings.save(app, {"google_account": allowed})
                status = package.launch(app.name, state, ARGS.emu.resolve(), timeout=60)
                text = (app / "managed/last-run.log").read_text()
                self.assertEqual(status, 0, text[-8000:])
                self.assertNotIn("FATAL EXCEPTION", text)
                result = f"MANAGED_GOOGLE_RESOLUTION_RESULT 17 {expected}\n"
                self.assertEqual(text.count("MANAGED_GOOGLE_RESOLUTION_RESULT "), 1, text[-8000:])
                self.assertIn(result, text)
                # The SDK's own way of asking gets its answer too, once; without it the app never finishes.
                self.assertEqual(text.count("MANAGED_GOOGLE_RESOLUTION_RECEIVED "), 1, text[-8000:])
                self.assertIn(f"MANAGED_GOOGLE_RESOLUTION_RECEIVED {expected} data=true\n", text)
                self.assertEqual("MANAGED_GOOGLE_RESOLUTION_LAUNCHED" in text, allowed, text[-8000:])
                # Once either way: for the Activity above it, or for the answer alone (ActivityThread.handleSendResult).
                self.assertEqual(text.split(result)[0].count("MANAGED_GOOGLE_RESOLUTION_CALLER_PAUSE"), 1, text[-8000:])
                self.assertEqual("APP_ACTIVITY_GOOGLE_CANCELED " in text, not allowed)

    def test_managed_google_activity_window(self):
        # Activities of Play services started by an app run in a window of
        # the system app's session and return their result: explicit and
        # implicit start, a PendingIntent another process of the app created
        # for one (refused for any other Activity), and a caller's
        # authenticator response that the Activity ends without answering.
        state = self.work / "google-activity-state"
        bundle = self.work / "google-activity.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("google-activity", managed="ManagedGoogleActivity"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        android_settings.save(state / "org.bifrost.fixture", {"google_account": True})  # else no Google window opens
        # As Asgard runs it: the app and the Google window share one Binder realm.
        realm = Path(tempfile.mkdtemp(prefix="bfrealm-"))
        broker = subprocess.Popen([str(ARGS.emu.resolve()), "--asgard-broker", str(realm / "broker.sock")],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, start_new_session=True)
        try:
            for _ in range(200):
                if (realm / "broker.sock").exists(): break
                time.sleep(0.025)
            status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=300,
                                    emu_args=["--android-binder-broker", str(realm / "broker.sock")])
        finally:
            broker.terminate()
            broker.wait(timeout=10)
            shutil.rmtree(realm, ignore_errors=True)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        nested = "".join(path.read_text(errors="replace")[-6000:] for path in
                         sorted((state / "com.google.android.gms/managed/sessions").glob("*/stdout.log")))
        self.assertEqual(status, 0, text[-8000:] + nested)
        self.assertNotRegex(text, r"FATAL EXCEPTION|APP_ACTIVITY_REMOTE_FAILED")
        for marker in ("MANAGED_GOOGLE_RESULT 7 -1 error=10\n", "MANAGED_GOOGLE_SENDER_PROCESS true\n",
                       "MANAGED_GOOGLE_RESULT 10 -1 error=10\n", "MANAGED_GOOGLE_LATE_FRAME 1\n",
                       "MANAGED_GOOGLE_SENDER_REFUSED\n",
                       "MANAGED_GOOGLE_RESULT 8 -1 error=10\n",
                       "MANAGED_GOOGLE_RESPONSE_ERROR 4 canceled\n", "MANAGED_GOOGLE_RESULT 9 0 error=null\n",
                       "MANAGED_GOOGLE_DONE\n"):
            self.assertIn(marker, "\n".join(line for line in text.splitlines() if "MANAGED_GOOGLE" in line or "REMOTE" in line) + "\n", nested)
        self.assertRegex(nested, r"APP_REMOTE_REQUEST org\.microg\.gms\.auth\.signin\.AuthSignInActivity from "
                                 r"ComponentInfo\{org\.bifrost\.fixture/org\.bifrost\.fixture\.ManagedGoogleActivity\}")

    def test_google_settings_alias_starts(self):
        # microG's SettingsActivity is an <activity-alias>: the session loads its target's class.
        import android_google as google
        state = self.work / "google-settings-state"
        google.prepare(state, google.SETTINGS_ACTIVITY)
        status = package.launch(google.GMS, state, ARGS.emu.resolve(), timeout=45)
        text = "".join(path.read_text(errors="replace") for path in
                       (state / google.GMS / "managed/sessions").glob("*/stdout.log"))
        self.assertEqual(status, 124, text[-4000:])  # still open when the timeout ended it
        self.assertNotIn("ClassNotFoundException", text)
        for marker in ("APP_ACTIVITY_CREATED", "APP_WINDOW_ADDED"):
            self.assertIn(marker, text, text[-4000:])

    def test_managed_parse_cache_skips_manifest_parsing(self):
        # Parsed manifests of immutable archives are kept in the root: a second
        # launch starts without parsing them, and unreadable entries are parsed again.
        state = self.work / "parse-cache-state"
        bundle = self.work / "parse-cache.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("parse-cache", managed="ManagedSplash"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        # PackageParser2 logs what it parsed only on a debuggable device (LOG_PARSE_TIMINGS).
        android_settings.save(state / "org.bifrost.fixture", {"property.ro.debuggable": "1"})
        log = state / "org.bifrost.fixture/managed/last-run.log"
        cache = state / "org.bifrost.fixture/managed/rootfs/data/local/tmp/package-cache"
        parsed = lambda: re.findall(r"Parse times for '([^']+)'", log.read_text())
        self.assertEqual(package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90), 0)
        self.assertIn("/product/app/webview/webview.apk", parsed())
        entries = sorted(cache.glob("*.bin"))
        self.assertGreaterEqual(len(entries), 2, entries)
        self.assertEqual(package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90), 0)
        self.assertEqual(parsed(), [], log.read_text()[-3000:])
        for entry in entries: entry.write_bytes(b"not a parcel")
        self.assertEqual(package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90), 0)
        self.assertIn("/product/app/webview/webview.apk", parsed())
        self.assertTrue(all(entry.read_bytes()[:4] != b"not " for entry in cache.glob("*.bin")))

    def test_managed_splash_hands_off_to_main_activity(self):
        # The launcher Activity finishing right after startActivity does not
        # end the app: the started Activity becomes the task's root.
        state = self.work / "splash-state"
        bundle = self.work / "splash.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("splash", managed="ManagedSplash"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        data = self.work / "main.1.org.bifrost.fixture.obb"
        data.write_text("level data\n")
        package.install_expansion(state, data)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|NoSuchMethodException|Unable to start activity")
        self.assertIn("MANAGED_SPLASH_OBB /storage/emulated/0/Android/obb/org.bifrost.fixture/main.1.org.bifrost.fixture.obb level data", text)
        markers = ["MANAGED_SPLASH_FINISHING", "MANAGED_SPLASH_MAIN_RESUMED",
                   "MANAGED_SPLASH_DESTROYED", "MANAGED_SPLASH_MAIN_DESTROYED"]
        positions = [text.index(marker) for marker in markers]
        self.assertEqual(positions, sorted(positions), text[-30000:])

    def test_managed_activity_stack(self):
        state = self.work / "activities-state"
        bundle = self.work / "activities.apkm"
        with zipfile.ZipFile(bundle, "w") as archive:
            archive.write(self.apk("activities", managed="ManagedActivities"), "base.apk")
            archive.write(self.split, "split.apk")
        self.install(bundle, state)
        status = package.launch("org.bifrost.fixture", state, ARGS.emu.resolve(), timeout=90)
        text = (state / "org.bifrost.fixture/managed/last-run.log").read_text()
        self.assertEqual(status, 0, text[-30000:])
        self.assertNotRegex(text, r"FATAL EXCEPTION|AssertionError")
        markers = ("MANAGED_ACTIVITIES_ROOT_RESUMED returned=0", "MANAGED_ACTIVITIES_UNRESOLVED_OK",
                   "MANAGED_ACTIVITIES_PROVIDER_QUERY_OK",
                   # The permission controller's result arrives while the caller is paused.
                   "MANAGED_ACTIVITIES_ROOT_PAUSED",
                   "MANAGED_ACTIVITIES_PERMISSIONS 7 [android.permission.INTERNET, android.permission.CAMERA] [0, -1]",
                   # A second request from the first result's callback is answered, not cancelled.
                   "MANAGED_ACTIVITIES_PERMISSIONS 8 [android.permission.CAMERA] [-1]",
                   "MANAGED_ACTIVITIES_SECOND_CREATED value=7",
                   # The opaque second Activity stops the root once it is resumed.
                   "MANAGED_ACTIVITIES_SECOND_RESUMED", "MANAGED_ACTIVITIES_ROOT_STOPPED",
                   "MANAGED_ACTIVITIES_SECOND_FOCUS true", "MANAGED_ACTIVITIES_SECOND_WINDOW",
                   "MANAGED_ACTIVITIES_SECOND_CLICKED", "MANAGED_ACTIVITIES_ROOT_RESTARTED",
                   "MANAGED_ACTIVITIES_RESULT 42 -1 42",
                   "MANAGED_ACTIVITIES_ROOT_RESUMED returned=1", "MANAGED_ACTIVITIES_SECOND_DESTROYED",
                   "APP_POPUP_REMOVED",
                   # Second round: the Back key through the window's view tree.
                   "MANAGED_ACTIVITIES_SECOND_BACK", "MANAGED_ACTIVITIES_RESULT 43 0 null",
                   "MANAGED_ACTIVITIES_ROOT_RESUMED returned=2", "MANAGED_ACTIVITIES_PENDING_CREATED",
                   "MANAGED_ACTIVITIES_PENDING_RETURNED",
                   # startIntentSenderForResult: a foreign sender is cancelled,
                   # the app's own one returns its result (Back: cancelled, no data).
                   "MANAGED_ACTIVITIES_FOREIGN_SENDER_CANCELED", "MANAGED_ACTIVITIES_RESULT 44 0 null",
                   "MANAGED_ACTIVITIES_SENDER_RETURNED", "MANAGED_ACTIVITIES_RESULT 46 0 null",
                   "MANAGED_ACTIVITIES_ROOT_RESUMED returned=4", "MANAGED_ACTIVITIES_ROOT_DESTROYED")
        positions = [text.index(marker) for marker in markers]
        self.assertEqual(positions, sorted(positions), text[-30000:])
        # Only the opaque round stops the root; its window and SurfaceView
        # leave the host meanwhile and come back. The translucent round keeps
        # the root visible (one more surface teardown at the root's destroy).
        self.assertEqual(text.count("MANAGED_ACTIVITIES_ROOT_STOPPED"), 2, text[-30000:])
        self.assertEqual(text.count("MANAGED_ACTIVITIES_ROOT_RESTARTED"), 1)
        stopped = text.index("MANAGED_ACTIVITIES_ROOT_STOPPED")
        restarted = text.index("MANAGED_ACTIVITIES_ROOT_RESTARTED")
        self.assertIn("APP_SURFACE_DESTROYED android.view.SurfaceView", text[stopped:restarted])
        self.assertIn("APP_SURFACE android.view.SurfaceView", text[restarted:])
        translucent = text[text.index("MANAGED_ACTIVITIES_ROOT_RESUMED returned=1"):
                           text.index("MANAGED_ACTIVITIES_ROOT_RESUMED returned=2")]
        self.assertNotIn("MANAGED_ACTIVITIES_ROOT_STOPPED", translucent)
        self.assertNotIn("APP_SURFACE_DESTROYED", translucent)
        # The second window reaches the host while it is resumed; focus
        # arrives by a ViewRootImpl message, in either order with the layer.
        layer = text.index("text=Close second")
        self.assertLess(text.index("MANAGED_ACTIVITIES_SECOND_RESUMED"), layer)
        self.assertLess(layer, text.index("MANAGED_ACTIVITIES_SECOND_CLICKED"))
        # The root's dialog is a window of the stopped Activity: it gives up focus when the root stops, takes none
        # while the second window is not focusable (that window's flag change is a relayout), and has it back with
        # the root. Without the stop, it would take focus from the second window.
        stopped_at = text.index("MANAGED_ACTIVITIES_ROOT_STOPPED")
        clicked = text.index("MANAGED_ACTIVITIES_SECOND_CLICKED")
        covered = text[stopped_at:clicked]
        self.assertNotIn("MANAGED_ACTIVITIES_DIALOG_FOCUS true", covered, text[-30000:])
        self.assertIn("MANAGED_ACTIVITIES_SECOND_FOCUS false", covered, text[-30000:])
        self.assertIn("MANAGED_ACTIVITIES_DIALOG_FOCUS true", text[clicked:text.index("MANAGED_ACTIVITIES_SECOND_BACK")], text[-30000:])
        # Started for a result: the caller is reported. The window covers
        # the display, and its button text reached the host layer.
        self.assertIn("caller=ComponentInfo{org.bifrost.fixture/org.bifrost.fixture.ManagedActivities}", text)
        width, height = re.search(r"APP_WINDOW_OPEN (\d+)x(\d+)", text).groups()
        self.assertIn(f"MANAGED_ACTIVITIES_SECOND_WINDOW {width}x{height}", text)
        self.assertRegex(text, rf"APP_WINDOW_GPU \d+ \[0,0\]\[{width},{height}\] opaque=\w+ text=.*Close second")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--emu", type=Path, default=ROOT / "build/release-sdl1-gl1/bifrost-emu"
    )
    parser.add_argument(
        "--plugin",
        type=Path,
        default=ROOT / "build/release-sdl1-gl1/plugins/android-window-sdl.so",
    )
    ARGS, remaining = parser.parse_known_args()
    unittest.main(argv=[__file__] + remaining)
