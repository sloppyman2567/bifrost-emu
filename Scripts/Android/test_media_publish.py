#!/usr/bin/env python3
"""What an app saves through MediaStore is copied to ~/Pictures/Bifrost/<app> or ~/Downloads/Bifrost/<app>, and nothing else is.

`FrameworkMediaStore` asks the supervisor (`publish_media`) to copy a finished file out of the app's shared storage.
The app is untrusted, so the copy must read only a regular file below DCIM, Pictures or Download of its /storage/emulated/0,
 never through a symlink at any step (the app can replace a folder of the path with a link to a host file), and
must never replace a file already in the host folder. These tests drive `publish_media` and the desktop-folder lookup
on temporary directories; the guest side is `ManagedServiceBatch`'s MANAGED_MEDIA_STORE_OK.
"""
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

PNG = b"\x89PNG\r\n\x1a\nbifrost"


class PublishMediaTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        base = Path(self.temporary.name)
        self.root, self.destination = base / "root", base / "Pictures/Bifrost/Umamusume"
        self.downloads = base / "Downloads/Bifrost/Umamusume"
        self.destinations = {"DCIM": self.destination, "Pictures": self.destination, "Download": self.downloads}
        self.pictures = self.root / "storage/emulated/0/Pictures"
        self.pictures.mkdir(parents=True)

    def tearDown(self):
        self.temporary.cleanup()

    def publish(self, path):
        return android_processes.publish_media(self.root, path, self.destinations)

    def test_a_saved_picture_is_copied_with_its_bytes(self):
        (self.pictures / "photo.png").write_bytes(PNG)
        self.assertEqual(self.publish("/storage/emulated/0/Pictures/photo.png"), {"name": "photo.png"})
        self.assertEqual((self.destination / "photo.png").read_bytes(), PNG)
        self.assertEqual(sorted(p.name for p in self.destination.iterdir()), ["photo.png"], "a temporary file was left")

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
        with mock.patch.dict(android_processes.MEDIA_DIRECTORIES, Pictures=("PICTURES", "Pictures", 32)), \
                self.assertRaises(ValueError):
            self.publish("/storage/emulated/0/Pictures/big.png")


class DesktopDirectoryTests(unittest.TestCase):
    def directory(self, text=None):
        with tempfile.TemporaryDirectory() as home:
            config = Path(home) / "config"
            config.mkdir()
            if text is not None:
                (config / "user-dirs.dirs").write_text(text)
            result = android_processes.desktop_directory("PICTURES", "Pictures", {"HOME": home, "XDG_CONFIG_HOME": str(config)})
            return str(result).replace(home, "~")

    def test_the_desktop_setting_is_followed(self):
        self.assertEqual(self.directory('# comment\nXDG_PICTURES_DIR="$HOME/Bilder"\n'), "~/Bilder")
        self.assertEqual(self.directory('XDG_PICTURES_DIR="/mnt/photos"\n'), "/mnt/photos")

    def test_no_setting_or_a_disabled_one_means_pictures(self):
        self.assertEqual(self.directory(), "~/Pictures")
        self.assertEqual(self.directory('XDG_PICTURES_DIR="$HOME"\n'), "~/Pictures")
        self.assertEqual(self.directory('XDG_PICTURES_DIR="relative"\n'), "~/Pictures")

    def test_each_shared_folder_has_its_desktop_folder(self):
        with tempfile.TemporaryDirectory() as home:
            (Path(home) / "user-dirs.dirs").write_text('XDG_DOWNLOAD_DIR="$HOME/Hentede filer"\n')
            folders = android_processes.media_destinations("Firefox", "org.mozilla.firefox",
                                                           {"HOME": home, "XDG_CONFIG_HOME": home})
            self.assertEqual({name: str(path.relative_to(home)) for name, path in folders.items()},
                             {"DCIM": "Pictures/Bifrost/Firefox", "Pictures": "Pictures/Bifrost/Firefox",
                              "Download": "Hentede filer/Bifrost/Firefox"})

    def test_the_folder_is_the_app_label_as_one_safe_name(self):
        self.assertEqual(android_processes.media_folder("Umamusume", "com.cygames.umamusume"), "Umamusume")
        self.assertEqual(android_processes.media_folder("A/B\\C\nD", "p"), "A B C D")
        self.assertEqual(android_processes.media_folder("..", "com.example"), "com.example")
        self.assertEqual(android_processes.media_folder(None, "com.example"), "com.example")


if __name__ == "__main__":
    unittest.main()
