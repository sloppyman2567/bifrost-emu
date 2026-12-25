#!/usr/bin/env python3
"""fetch-realworld-libs.sh, fetch-curl-deps.sh and install-rootfs.sh --full against a broken or changed mirror, and
fetch-game-libs.py --library against a small mirror of its own.

Offline: a fake `curl` earlier on PATH serves a small mirror from a temporary directory, or fails
the way the real one does. It logs its arguments, so the download limits can be checked too."""
import gzip
import hashlib
import io
import lzma
import os
import runpy
import shutil
import subprocess
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

REPOSITORY = Path(__file__).resolve().parents[2]
FAKE_CURL = r'''#!/bin/bash
printf '%s\n' "$*" >> "$FAKE_CURL_LOG"
while [ $# -gt 0 ]; do
    case "$1" in
        -o) output="$2"; shift ;;
        http*) url="$1" ;;
    esac
    shift
done
case "$FAKE_CURL_MODE:$url" in
    timeout-index:*Packages.gz) echo "curl: (28) Operation timed out after 90001 milliseconds" >&2; exit 28 ;;
    missing-deb:*.deb) echo "curl: (22) The requested URL returned error: 404" >&2; exit 22 ;;
esac
source="$FAKE_MIRROR/${url#http://deb.debian.org/debian/}"
[ -f "$source" ] || { echo "curl: (22) The requested URL returned error: 404" >&2; exit 22; }
cp "$source" "$output"
'''


def make_deb(path, library, directory="usr/lib"):
    """A .deb holding <directory>/<library>, in the layout the fetchers unpack."""
    work = path.parent / (path.name + ".build")
    work.mkdir()
    with tarfile.open(work / "data.tar.xz", "w:xz") as data:
        info = tarfile.TarInfo(f"./{directory}/{library}")
        content = b"library " + library.encode()
        info.size = len(content)
        data.addfile(info, io.BytesIO(content))
    (work / "debian-binary").write_text("2.0\n")
    subprocess.run(["ar", "rc", str(path.resolve()), "debian-binary", "data.tar.xz"], cwd=work, check=True)
    shutil.rmtree(work)


class ProgramLibraryTests(unittest.TestCase):
    """fetch-game-libs.py --library, which bifrost-emu --setup-rootfs --for PROGRAM runs."""
    PACKAGES = {"libsynth3": ("libsynth.so.3", "libc6 (>= 2.17), libudev1, libpulse0"), "libudev1": ("libudev.so.1", ""),
                "libpulse0": ("libpulse-simple.so.0", ""), "libnew1": ("libnew.so.1", "libc6 (>= 9.9)")}

    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="bifrost-program-libraries."))
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)
        self.mirror = self.work / "mirror"
        self.suite = self.mirror / "dists/trixie"
        (self.suite / "main/binary-arm64").mkdir(parents=True)
        (self.mirror / "pool").mkdir()
        self.rootfs = self.work / "rootfs"
        for directory in ("lib", "etc", "usr/lib"):
            (self.rootfs / directory).mkdir(parents=True)
        (self.rootfs / "lib/libc.so.6").write_text("GNU C Library stable release version 2.44.")
        index, contents = "", "usr/lib/aarch64-linux-gnu/libsynth.so  libdevel/libsynth-dev\n"
        for name, (library, depends) in self.PACKAGES.items():
            deb = self.mirror / f"pool/{name}.deb"
            make_deb(deb, library, "usr/lib/aarch64-linux-gnu")
            index += (f"Package: {name}\nVersion: 1.0\nDepends: {depends}\nFilename: pool/{name}.deb\n"
                      f"Size: {deb.stat().st_size}\nSHA256: {hashlib.sha256(deb.read_bytes()).hexdigest()}\n\n")
            # A transitional package in front of the real one.
            contents += f"usr/lib/aarch64-linux-gnu/{library}    oldlibs/{name}-compat,libs/{name}\n"
        self.write_suite(index, contents)

    def write_suite(self, index, contents):
        files = {"main/binary-arm64/Packages.xz": lzma.compress(index.encode()), "main/Contents-arm64.gz": gzip.compress(contents.encode())}
        for path, data in files.items():
            (self.suite / path).write_bytes(data)
        (self.suite / "Release").write_text("SHA256:\n" + "".join(
            f" {hashlib.sha256(data).hexdigest()} {len(data):>8} {path}\n" for path, data in files.items()))

    def add(self, *names):
        return subprocess.run(["python3", "-I", str(REPOSITORY / "Scripts/Setup/fetch-game-libs.py"), str(self.rootfs), "--mirror",
                               self.mirror.as_uri(), *(part for name in names for part in ("--library", name))],
                              capture_output=True, text=True)

    def installed(self):
        return sorted(path.name for path in (self.rootfs / "usr/lib").iterdir())

    def test_adds_the_package_and_what_it_needs(self):
        result = self.add("libsynth.so.3")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertEqual(self.installed(), ["libsynth.so.3", "libudev.so.1"])  # libpulse0 comes from the host
        listed = (self.rootfs / "etc/bifrost-program-libs.txt").read_text()
        self.assertIn("libsynth3 1.0 ", listed)
        self.assertFalse((self.rootfs / "etc/bifrost-game-libs.txt").exists())  # --games --check compares that one
        shutil.rmtree(self.mirror / "pool")
        self.assertEqual(self.add("libsynth.so.3").returncode, 0)  # nothing left to download

    def test_says_what_it_cannot_add_and_adds_the_rest(self):
        result = self.add("libudev.so.1", "libpulse-simple.so.0", "libcrypto.so.1.1")
        self.assertEqual(result.returncode, 4, result.stdout + result.stderr)
        self.assertEqual(self.installed(), ["libudev.so.1"])
        self.assertIn("not added: libpulse-simple.so.0 belongs to the graphics, sound or window system", result.stderr)
        self.assertIn("not added: Debian trixie has no libcrypto.so.1.1", result.stderr)

    def test_a_bad_download_changes_nothing(self):
        (self.mirror / "pool/libudev1.deb").write_bytes(b"damaged")
        result = self.add("libsynth.so.3")
        self.assertEqual(result.returncode, 1)
        self.assertIn("libudev1 does not match the package index", result.stderr)
        self.assertEqual(self.installed(), [])
        (self.suite / "main/Contents-arm64.gz").write_bytes(b"damaged")
        self.assertIn("Contents-arm64.gz does not match the hash", self.add("libsynth.so.3").stderr)

    def test_needs_a_newer_glibc(self):
        result = self.add("libnew.so.1")
        self.assertEqual(result.returncode, 1)
        self.assertIn("libnew1 needs glibc >= 9.9", result.stderr)
        self.assertEqual(self.installed(), [])


class RootfsLibraryFetchTests(unittest.TestCase):
    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="bifrost-library-fetch."))
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)
        self.bin = self.work / "bin"
        self.bin.mkdir()
        (self.bin / "curl").write_text(FAKE_CURL)
        (self.bin / "curl").chmod(0o755)
        self.log = self.work / "curl.log"
        self.mirror = self.work / "mirror"
        self.rootfs = self.work / "rootfs"
        (self.rootfs / "lib").mkdir(parents=True)
        # A libblkid1 version unlike the one the script once hard-coded.
        pool = self.mirror / "pool/main/u/util-linux"
        pool.mkdir(parents=True)
        self.deb = "libblkid1_9.99-1+deb12u9_arm64.deb"
        make_deb(pool / self.deb, "libblkid.so.1.1.0")
        self.write_index(f"Package: libblkid1\nVersion: 9.99\nFilename: pool/main/u/util-linux/{self.deb}\n\n"
                         "Package: libcurl4\nFilename: pool/main/c/curl/libcurl4_9.99_arm64.deb\n\n".encode())
        self.environment = {**os.environ, "PATH": f"{self.bin}:{os.environ['PATH']}", "FAKE_CURL_LOG": str(self.log),
                            "FAKE_MIRROR": str(self.mirror)}

    def write_index(self, content, packed=True):
        index = self.mirror / "dists/bookworm/main/binary-arm64/Packages.gz"
        index.parent.mkdir(parents=True, exist_ok=True)
        index.write_bytes(gzip.compress(content) if packed else content)

    def run_script(self, script, *arguments, mode="", cwd=REPOSITORY):
        return subprocess.run([str(cwd / "Scripts/Setup" / script), *arguments], capture_output=True, text=True, cwd=cwd,
                              env={**self.environment, "FAKE_CURL_MODE": mode})

    def test_pool_paths_come_from_the_index(self):
        result = self.run_script("fetch-realworld-libs.sh", str(self.rootfs))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn(f"{self.deb} ... OK", result.stdout)
        self.assertEqual((self.rootfs / "lib/libblkid.so.1.1.0").read_text(), "library libblkid.so.1.1.0")
        self.assertTrue((self.rootfs / "lib/libblkid.so.1").is_symlink())
        self.assertIn("libselinux1: NOT FOUND in index", result.stdout)     # reported and skipped
        self.assertIn("1 packages installed, 7 failed", result.stdout)

    def test_a_relative_rootfs_works(self):
        result = self.run_script("fetch-realworld-libs.sh", os.path.relpath(self.rootfs, REPOSITORY))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue((self.rootfs / "lib/libblkid.so.1.1.0").is_file())

    def test_the_index_gets_a_longer_limit_than_a_deb(self):
        self.run_script("fetch-realworld-libs.sh", str(self.rootfs))
        lines = self.log.read_text().splitlines()
        index = next(line for line in lines if "Packages.gz" in line)
        deb = next(line for line in lines if self.deb in line)
        self.assertRegex(index, r"--max-time (\d{3,})")
        self.assertGreater(int(index.split("--max-time ")[1].split()[0]), 90)
        self.assertIn("--speed-limit", index)                               # a stall still ends it
        self.assertIn("--max-time 90 ", deb)

    def test_index_failure_exits_nonzero_with_curls_own_error(self):
        for script in ("fetch-curl-deps.sh", "fetch-realworld-libs.sh"):
            result = self.run_script(script, str(self.rootfs), mode="timeout-index")
            self.assertEqual(result.returncode, 1, script)
            self.assertIn("curl: (28) Operation timed out", result.stderr)
            self.assertIn("could not download Packages.gz", result.stderr)

    def test_a_corrupt_index_is_an_error_not_an_empty_success(self):
        self.write_index(b"this is not gzip", packed=False)
        for script in ("fetch-curl-deps.sh", "fetch-realworld-libs.sh"):
            result = self.run_script(script, str(self.rootfs))
            self.assertEqual(result.returncode, 1, script)
            self.assertIn("corrupt or lists no packages", result.stderr)

    def test_a_failed_deb_shows_curls_error_and_the_run_continues(self):
        result = self.run_script("fetch-curl-deps.sh", str(self.rootfs), mode="missing-deb")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("libcurl4_9.99_arm64.deb ... FAILED: curl: (22)", result.stdout)
        self.assertIn("0 packages installed, 27 failed", result.stdout)

    def test_a_missing_rootfs_is_reported_before_any_download(self):
        result = self.run_script("fetch-curl-deps.sh", str(self.work / "absent"))
        self.assertEqual(result.returncode, 1)
        self.assertIn("create the rootfs first", result.stderr)
        self.assertFalse(self.log.exists())

    def fake_checkout(self):
        """Just enough for install-rootfs.sh: a stub rootfs build and ld cache, the real fetchers."""
        checkout = self.work / "checkout"
        setup = checkout / "Scripts/Setup"
        setup.mkdir(parents=True)
        for name in ("install-rootfs.sh", "fetch-curl-deps.sh", "fetch-realworld-libs.sh", "debian-arm64-index.sh", "fetch-rootfs-runtime.py"):
            shutil.copy2(REPOSITORY / "Scripts/Setup" / name, setup / name)
        (setup / "setup-rootfs.sh").write_text(
            '#!/bin/bash\nmkdir -p "$1/lib"\n'
            'for lib in ld-linux-aarch64.so.1 libc.so.6 ld-musl-aarch64.so.1; do echo stub > "$1/lib/$lib"; done\n')
        (setup / "setup-rootfs.sh").chmod(0o755)
        (setup / "make-ld-cache.py").write_text('import sys\nopen(sys.argv[1] + "/etc-ld-cache", "w").close()\n')
        (checkout / "Tools/aarch64-linux-gnu-cross").mkdir(parents=True)
        (checkout / "Tools/aarch64-linux-musl-cross").mkdir(parents=True)
        return checkout

    def test_empty_runtime_file_keeps_the_previous_install(self):
        checkout = self.fake_checkout()
        setup = checkout / "Scripts/Setup/setup-rootfs.sh"
        good = setup.read_text()
        prefix = self.work / "prefix"
        root = prefix / "share/bifrost/rootfs"
        root.mkdir(parents=True)
        (root / "keep").touch()
        for lib in ("ld-linux-aarch64.so.1", "libc.so.6", "ld-musl-aarch64.so.1"):
            with self.subTest(lib=lib):
                setup.write_text(good + f': > "$1/lib/{lib}"\n')
                result = self.run_script("install-rootfs.sh", "--prefix", str(prefix), "--no-fetch", cwd=checkout)
                self.assertEqual(result.returncode, 1)
                self.assertIn(f"/lib/{lib}", result.stderr)
                self.assertTrue((root / "keep").exists())
                self.assertFalse(list(root.parent.glob(".rootfs-*")))

    def test_never_replace_unrelated_data(self):
        checkout = self.fake_checkout()
        prefix = self.work / "prefix"
        root = prefix / "share/bifrost/rootfs"
        root.mkdir(parents=True)
        (root / "keep").touch()
        result = self.run_script("install-rootfs.sh", "--prefix", str(prefix), "--no-fetch", cwd=checkout)
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue((root / "keep").exists())
        self.assertFalse(list(root.parent.glob(".rootfs-*")))

    def test_reinstall_and_games_update_replace_only_the_rootfs_link(self):
        checkout = self.fake_checkout()
        (checkout / "Scripts/Setup/fetch-game-libs.py").write_text(
            'import sys, pathlib\nif "--check" in sys.argv: sys.exit(1)\n'
            'pathlib.Path(sys.argv[1], "updated").touch()\n')
        for games in (False, True):
            with self.subTest(games=games):
                prefix = self.work / f"prefix-{games}"
                root = prefix / ("share/bifrost/rootfs.d/games" if games else "share/bifrost/rootfs")
                target = root.with_name("external")
                (target / "lib").mkdir(parents=True)
                loader = target / "lib/ld-linux-aarch64.so.1"
                loader.write_bytes(b"original")
                root.symlink_to(target.name)
                options = ["--games"] if games else []
                result = self.run_script("install-rootfs.sh", "--prefix", str(prefix), "--no-fetch",
                                         *options, cwd=checkout)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                self.assertFalse(root.is_symlink())
                self.assertEqual(loader.read_bytes(), b"original")
                self.assertFalse((target / "updated").exists())
                self.assertEqual((root / "updated").exists(), games)
                self.assertEqual((root / "lib" / loader.name).read_bytes(), b"original" if games else b"stub\n")
                self.assertFalse(list(root.parent.glob(".rootfs-*")))

    def test_failed_publish_preserves_old_rootfs_even_if_restore_fails(self):
        checkout = self.fake_checkout()
        move = self.bin / "mv"
        for linked, fail_restore in ((False, False), (False, True), (True, False), (True, True)):
            with self.subTest(linked=linked, fail_restore=fail_restore):
                prefix = self.work / f"prefix-{linked}-{fail_restore}"
                root = prefix / "share/bifrost/rootfs"
                target = root.with_name("external") if linked else root
                (target / "lib").mkdir(parents=True)
                (target / "lib/ld-linux-aarch64.so.1").write_bytes(b"previous")
                if linked:
                    root.symlink_to(target.name)
                # Fail the second rename (publish), optionally the third (restore) too.
                move.write_text('#!/bin/bash\ncase "$*" in\n'
                                '  *.rootfs-new.*) exit 1 ;;\n'
                                + ('  *.rootfs-old.*) [[ ${!#} != */rootfs ]] || exit 1 ;;\n' if fail_restore else '')
                                + 'esac\nexec /usr/bin/mv "$@"\n')
                move.chmod(0o755)
                result = self.run_script("install-rootfs.sh", "--prefix", str(prefix), "--no-fetch", cwd=checkout)
                self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
                self.assertFalse(list(root.parent.glob(".rootfs-new.*")))
                backups = list(root.parent.glob(".rootfs-old.*"))
                self.assertEqual(len(backups), int(fail_restore))
                saved = backups[0] if fail_restore else root
                if linked:
                    self.assertEqual(os.readlink(saved), target.name)
                self.assertEqual((saved / "lib/ld-linux-aarch64.so.1").read_bytes(), b"previous")
                self.assertIn(str(saved), result.stderr)

    def test_pinned_runtime_accepts_only_verified_cache_bytes(self):
        helper = runpy.run_path(str(REPOSITORY / "Scripts/Setup/fetch-rootfs-runtime.py"))
        load = helper["load_package"]
        content = b"fixture: these are the expected bytes"
        sha = hashlib.sha256(content).hexdigest()
        relative = "pool/libc6_arm64.deb"
        file = self.work / Path(relative).name
        file.write_bytes(content)
        with patch.dict(load.__globals__, {"urlopen": Mock(side_effect=AssertionError("unexpected download"))}):
            self.assertEqual(load(self.work, relative, len(content), sha, True), content)
            file.write_bytes(content[::-1])
            with self.assertRaisesRegex(ValueError, "missing or damaged"):
                load(self.work, relative, len(content), sha, True)
        with patch.dict(load.__globals__, {"urlopen": lambda *_, **__: io.BytesIO(content[::-1])}):
            with self.assertRaisesRegex(ValueError, "pinned size and SHA-256"):
                load(self.work, relative, len(content), sha, False)
        self.assertEqual(file.read_bytes(), content[::-1])

    def test_missing_244_download_keeps_existing_profile_and_default(self):
        checkout = self.fake_checkout()
        prefix = self.work / "prefix"
        base = prefix / "share/bifrost"
        profile = base / "rootfs.d/glibc-2.44"
        (profile / "lib").mkdir(parents=True)
        (profile / "lib/ld-linux-aarch64.so.1").write_bytes(b"previous")
        (base / "rootfs").mkdir()
        (base / "rootfs/keep").touch()
        self.environment["XDG_CACHE_HOME"] = str(self.work / "empty-cache")
        self.environment.pop("AARCH64_SYSROOT", None)
        result = self.run_script("install-rootfs.sh", "--prefix", str(prefix), "--glibc-2.44", "--no-fetch", cwd=checkout)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        self.assertIn("missing or damaged", result.stderr)
        self.assertEqual((profile / "lib/ld-linux-aarch64.so.1").read_bytes(), b"previous")
        self.assertTrue((base / "rootfs/keep").is_file())
        self.assertFalse(list(profile.parent.glob(".rootfs-*")))

    def test_full_rootfs_survives_a_mirror_failure(self):
        prefix = self.work / "prefix"
        result = self.run_script("install-rootfs.sh", "--prefix", str(prefix), "--full", "--no-fetch",
                                 mode="timeout-index", cwd=self.fake_checkout())
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertIn("curl: (28) Operation timed out", result.stderr)
        self.assertIn("warning: fetch-realworld-libs.sh failed", result.stderr)
        self.assertIn("warning: fetch-curl-deps.sh failed", result.stderr)
        self.assertTrue((prefix / "share/bifrost/rootfs/lib/ld-linux-aarch64.so.1").exists())
        self.assertTrue((prefix / "share/bifrost/rootfs/etc-ld-cache").exists())  # the cache step still ran


if __name__ == "__main__":
    unittest.main()
