#!/usr/bin/env python3
"""What an app saves through MediaStore appears in ~/Bifrost/Pictures/<app> or ~/Bifrost/Downloads/<app>, and nothing else does.

`FrameworkMediaStore` asks the supervisor (`publish_media`) to hard-link a finished file out of the app's shared
storage, or to copy it where a link is impossible. The app is untrusted, so only a regular file below DCIM, Pictures or
Download of its /storage/emulated/0 is published, never through a symlink at any step (the app can replace a folder of the
path with a link to a host file), and never over a file already in the host folder. These tests drive `publish_media` on
temporary directories; the guest side is `ManagedServiceBatch`'s MANAGED_MEDIA_STORE_OK.
"""
import errno
import json
import os
import socket
import struct
import sys
import tempfile
import threading
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_processes

def patch_environment(name):
    """The environment without `name`."""
    return mock.patch.dict(os.environ, {key: value for key, value in os.environ.items() if key != name}, clear=True)


PNG = b"\x89PNG\r\n\x1a\nbifrost"


class PublishMediaTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        base = Path(self.temporary.name)
        self.root, self.destination = base / "root", base / "Bifrost/Pictures/Umamusume"
        self.downloads = base / "Bifrost/Downloads/Umamusume"
        self.destinations = {"DCIM": self.destination, "Pictures": self.destination, "Download": self.downloads}
        self.pictures = self.root / "storage/emulated/0/Pictures"
        self.pictures.mkdir(parents=True)

    def tearDown(self):
        self.temporary.cleanup()

    def publish(self, path):
        return android_processes.publish_media(self.root, path, self.destinations)

    def test_a_saved_picture_is_the_same_file_and_outlives_the_app(self):
        saved = self.pictures / "photo.png"
        saved.write_bytes(PNG)
        self.assertEqual(self.publish("/storage/emulated/0/Pictures/photo.png"), {"name": "photo.png"})
        self.assertTrue(saved.samefile(self.destination / "photo.png"), "the picture takes its space twice")
        self.assertEqual(sorted(p.name for p in self.destination.iterdir()), ["photo.png"], "a temporary file was left")
        saved.unlink()
        self.assertEqual((self.destination / "photo.png").read_bytes(), PNG)

    def test_deleting_in_the_app_takes_only_the_same_file_away(self):
        path = "/storage/emulated/0/Pictures/photo.png"
        remove = lambda: android_processes.remove_media(self.root, path, self.destinations)
        saved = self.pictures / "photo.png"; saved.write_bytes(PNG)
        self.assertEqual(remove(), {"removed": 0})                              # nothing was published yet
        self.publish(path)
        (self.destination / "photo.png").rename(self.destination / "holiday.png")          # renamed there, still the same file
        (self.destination / "photo.png").write_bytes(b"mine")
        moved = self.destination.parent / "kept.png"; os.link(saved, moved)
        (self.destination / "link.png").symlink_to(saved)
        self.assertEqual(remove(), {"removed": 1})
        self.assertEqual(sorted(p.name for p in self.destination.iterdir()), ["link.png", "photo.png"])
        self.assertEqual(((self.destination / "photo.png").read_bytes(), moved.read_bytes()), (b"mine", PNG))
        for outside in ("/data/secret", "/storage/emulated/0/Pictures/../../../../etc/passwd", "/storage/emulated/0/Pictures/missing.png"):
            with self.assertRaises((ValueError, OSError)): android_processes.remove_media(self.root, outside, self.destinations)

    def test_a_saved_file_opens_on_the_desktop_and_a_program_only_shows_its_folder(self):
        calls = []
        def show(name, activation=None):
            return android_processes.open_media(self.root, f"/storage/emulated/0/Pictures/{name}", self.destinations, [-100.0, None],
                                                opener="/bin/open", popen=lambda command, **o: calls.append((command, o["env"])), activation=activation)
        for name in ("photo.PNG", "tool.desktop", "run.sh", "page.html", "drawing.svg", "photo.png.desktop"):
            (self.pictures / name).write_bytes(name.encode()); self.publish(f"/storage/emulated/0/Pictures/{name}")
            self.assertEqual(show(name), {"opened": True})
        folder = str(self.destination)
        self.assertEqual([command for command, _ in calls], [["/bin/open", folder + "/photo.PNG"], *[["/bin/open", folder]] * 5])
        (self.destination / "photo.PNG").rename(self.destination / "photo.desktop")          # it opens by the name it has there
        show("photo.PNG"); self.assertEqual(calls[-1][0][1], folder)
        show("photo.PNG", "a-token"); self.assertEqual(calls[-1][1]["XDG_ACTIVATION_TOKEN"], "a-token")
        with patch_environment("XDG_ACTIVATION_TOKEN"):
            for bad in ("two words", "x" * 513, "new\nline", 7): show("photo.PNG", bad); self.assertNotIn("XDG_ACTIVATION_TOKEN", calls[-1][1])
        with self.assertRaises(ValueError): show("../../../../../etc/passwd")
        with self.assertRaises(OSError): show("missing.png")

    def test_a_folder_on_another_disk_gets_a_copy(self):
        saved, link = self.pictures / "photo.png", os.link
        saved.write_bytes(PNG)
        self.destination.mkdir(parents=True)
        (self.destination / "photo.png").write_bytes(b"mine")

        def other_disk(source, *arguments, **options):
            if str(source).startswith("/proc/"):
                raise OSError(errno.EXDEV, "Invalid cross-device link")
            return link(source, *arguments, **options)

        with mock.patch.object(android_processes.os, "link", other_disk):
            self.assertEqual(self.publish("/storage/emulated/0/Pictures/photo.png"), {"name": "photo (1).png"})
        copy = self.destination / "photo (1).png"
        self.assertEqual((copy.read_bytes(), copy.stat().st_mode & 0o777), (PNG, 0o644))
        self.assertFalse(saved.samefile(copy))
        self.assertEqual(sorted(p.name for p in self.destination.iterdir()), ["photo (1).png", "photo.png"])

    def test_a_second_picture_of_the_same_name_never_replaces_the_first(self):
        self.destination.mkdir(parents=True)
        (self.destination / "photo.png").write_bytes(b"mine")
        (self.pictures / "photo.png").write_bytes(PNG)
        self.assertEqual(self.publish("/storage/emulated/0/Pictures/photo.png"), {"name": "photo (1).png"})
        self.assertEqual(self.publish("/storage/emulated/0/Pictures/photo.png"), {"name": "photo (2).png"})
        self.assertEqual((self.destination / "photo.png").read_bytes(), b"mine")
        self.assertEqual((self.destination / "photo (2).png").read_bytes(), PNG)

    def test_dcim_and_subfolders_are_published(self):
        (self.root / "storage/emulated/0/DCIM/Camera").mkdir(parents=True)
        (self.root / "storage/emulated/0/DCIM/Camera/shot.jpg").write_bytes(PNG)
        (self.pictures / "Game").mkdir()
        (self.pictures / "Game/card").write_bytes(PNG)
        self.assertEqual(self.publish("/storage/emulated/0/DCIM/Camera/shot.jpg"), {"name": "shot.jpg"})
        self.assertEqual(self.publish("/storage/emulated/0/Pictures/Game/card"), {"name": "card"})

    def test_a_download_goes_to_the_downloads_folder(self):
        folder = self.root / "storage/emulated/0/Download"
        folder.mkdir()
        (folder / "game.zip").write_bytes(PNG)
        self.assertEqual(self.publish("/storage/emulated/0/Download/game.zip"), {"name": "game.zip"})
        self.assertEqual((self.downloads / "game.zip").read_bytes(), PNG)
        self.assertEqual((self.downloads / "game.zip").stat().st_mode & 0o777, 0o644, "a download must not be executable")
        self.assertFalse(self.destination.exists(), "a download reached the Pictures folder")

    def test_a_long_copy_does_not_hold_up_other_requests(self):
        (self.pictures / "photo.png").write_bytes(PNG)
        copying, finish = threading.Event(), threading.Event()
        original = android_processes.publish_media

        def slow(*arguments):
            copying.set()
            finish.wait(20)
            return original(*arguments)

        host = object.__new__(android_processes.ProcessHost)  # without the emulator its constructor starts
        host.root, host.media_destinations, host.token = self.root, self.destinations, "private test socket only"
        host.children, host.lock, host.publisher = {}, threading.Lock(), ThreadPoolExecutor(2)
        self.addCleanup(host.publisher.shutdown)

        def request(operation, **values):
            client, server = socket.socketpair()
            data = json.dumps({"token": host.token, "operation": operation, **values}).encode()
            client.sendall(struct.pack("!I", len(data)) + data)
            with server:
                host.serve(server)
            client.settimeout(20)
            return client

        def answer(client):
            with client:
                length = struct.unpack("!I", host.receive(client, 4))[0]
                return json.loads(host.receive(client, length))

        with mock.patch.object(android_processes, "publish_media", slow):
            pending = request("publish_media", path="/storage/emulated/0/Pictures/photo.png")
            self.assertTrue(copying.wait(20))
            self.assertEqual(answer(request("stop", key="absent")), {"stopped": False})
            finish.set()
            self.assertEqual(answer(pending), {"name": "photo.png"})
        self.assertEqual(answer(request("publish_media", path="/data/secret")),
                         {"error": "Only files in DCIM/, Pictures/ or Download/ of shared storage are published"})

    def test_paths_outside_the_shared_folders_are_refused(self):
        (self.root / "storage/emulated/0/Music").mkdir(parents=True)
        (self.root / "storage/emulated/0/Music/x.png").write_bytes(PNG)
        (self.pictures / ".hidden.png").write_bytes(PNG)
        for path in ("/storage/emulated/0/Music/x.png", "/storage/emulated/0/Pictures/../Music/x.png",
                     "/storage/emulated/0/Pictures//photo.png", "storage/emulated/0/Pictures/photo.png",
                     "/data/user/0/app/Pictures/photo.png", "/storage/emulated/0/Pictures",
                     "/storage/emulated/0/Pictures/.hidden.png", "/storage/emulated/0/Pictures/a\x00b.png", 7):
            with self.subTest(path=path), self.assertRaises(ValueError):
                self.publish(path)
        self.assertFalse(self.destination.exists() and any(self.destination.iterdir()))

    def test_a_symlink_at_any_step_is_refused(self):
        secret = Path(self.temporary.name) / "secret"
        secret.mkdir()
        (secret / "key.png").write_bytes(b"host file")
        (self.pictures / "link.png").symlink_to(secret / "key.png")
        (self.pictures / "folder").symlink_to(secret)
        for path in ("/storage/emulated/0/Pictures/link.png", "/storage/emulated/0/Pictures/folder/key.png"):
            with self.subTest(path=path), self.assertRaises(OSError):
                self.publish(path)
        # A link replacing a folder higher up, the shared-storage root itself.
        storage = self.root / "storage/emulated/0"
        os.rename(storage, self.root / "storage/emulated/moved")
        storage.symlink_to(self.root / "storage/emulated/moved")
        with self.assertRaises(OSError):
            self.publish("/storage/emulated/0/Pictures/link.png")
        self.assertFalse(self.destination.exists() and any(self.destination.iterdir()))

    def test_special_and_oversized_files_are_refused(self):
        os.mkfifo(self.pictures / "pipe.png")
        with self.assertRaises(ValueError):
            self.publish("/storage/emulated/0/Pictures/pipe.png")
        (self.pictures / "big.png").write_bytes(b"x" * 64)
        with mock.patch.dict(android_processes.MEDIA_DIRECTORIES, Pictures=("Pictures", 32)), \
                self.assertRaises(ValueError):
            self.publish("/storage/emulated/0/Pictures/big.png")


class MediaDestinationTests(unittest.TestCase):
    def test_every_app_has_its_folders_in_one_shared_folder(self):
        folders = android_processes.media_destinations("Firefox", "org.mozilla.firefox", "/home/user")
        self.assertEqual({name: str(path) for name, path in folders.items()},
                         {"DCIM": "/home/user/Bifrost/Pictures/Firefox", "Pictures": "/home/user/Bifrost/Pictures/Firefox",
                          "Download": "/home/user/Bifrost/Downloads/Firefox"})

    def test_the_folder_is_the_app_label_as_one_safe_name(self):
        for label, package, name in (("Umamusume", "com.cygames.umamusume", "Umamusume"), ("A/B\\C\nD", "p", "A B C D"),
                                     ("..", "com.example", "com.example"), (None, "com.example", "com.example")):
            with self.subTest(label=label):
                self.assertEqual(android_processes.media_destinations(label, package, "/home/user")["Pictures"],
                                 Path("/home/user/Bifrost/Pictures") / name)


if __name__ == "__main__":
    unittest.main()
