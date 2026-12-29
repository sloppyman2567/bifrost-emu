#!/usr/bin/env python3
"""download_progress.py: the progress lines of the Android setup's downloads (terminal and piped), the helpers, and
fetch, which keeps and resumes an interrupted download (against a local HTTP server that can honour or ignore Range)."""
import hashlib
import http.server
import io
import os
from pathlib import Path
import re
import shutil
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Tools/Android"))
import android_media
import download_progress as progress


class Stream(io.StringIO):
    def __init__(self, tty):
        super().__init__()
        self.tty = tty

    def isatty(self):
        return self.tty


class Clock:
    def __init__(self):
        self.now = 100.0

    def __call__(self):
        return self.now


class Response(io.BytesIO):
    def __init__(self, data, length=True):
        super().__init__(data)
        self.headers = {"Content-Length": str(len(data))} if length else {}


MIB = 1 << 20


class ProgressTests(unittest.TestCase):
    def test_sizes_and_times_read_naturally(self):
        self.assertEqual(progress.format_size(512), "512 B")
        self.assertEqual(progress.format_size(3 * 1024), "3.0 KiB")
        self.assertEqual(progress.format_size(734 * MIB), "734.0 MiB")
        self.assertEqual(progress.format_size(3 << 30), "3.0 GiB")
        self.assertEqual((progress.format_time(5), progress.format_time(65), progress.format_time(3725)),
                         ("0:05", "1:05", "1:02:05"))

    def test_piped_output_prints_every_ten_percent_after_two_seconds_and_a_summary(self):
        # 80 MiB at 8 MiB/s in exact quarter-second steps: nothing for two seconds, then a line per ten percent.
        stream, clock = Stream(False), Clock()
        bar = progress.Progress("image", 80 * MIB, stream, clock)
        for _ in range(40):
            clock.now += 0.25
            bar.advance(2 * MIB)
        bar.finish()
        lines = stream.getvalue().splitlines()
        self.assertNotIn("\r", stream.getvalue())
        self.assertEqual([line.split("%")[0].removeprefix("image: ") for line in lines[:-1]],
                         [str(percent) for percent in range(20, 101, 10)])
        self.assertEqual(lines[0], "image: 20%  16.0 MiB/80.0 MiB  8.0 MiB/s  ETA 0:08")
        self.assertEqual(lines[-1], "image: 80.0 MiB in 0:10 (8.0 MiB/s)")

    def test_a_terminal_updates_one_line_in_place_and_ends_with_a_summary(self):
        stream, clock = Stream(True), Clock()
        bar = progress.Progress("image", 100 * MIB, stream, clock)
        for _ in range(25):
            clock.now += 0.25
            bar.advance(2 * MIB)
        text = stream.getvalue()
        self.assertIn("\r\x1b[K", text)
        self.assertNotIn("\n", text)
        last = text.split("\r\x1b[K")[-1]
        self.assertRegex(last, r"^image  \[=+>? *\] +50%  50\.0 MiB/100\.0 MiB  8\.0 MiB/s  ETA 0:06$")
        bar.finish()
        self.assertTrue(stream.getvalue().endswith("\r\x1b[Kimage: 50.0 MiB in 0:06 (8.0 MiB/s)\n"))

    def test_slow_tail_uses_recent_bytes_but_summary_averages_only_new_bytes(self):
        stream, clock = Stream(True), Clock()
        bar = progress.Progress("image", 1100 * MIB, stream, clock, resumed=76 * MIB)
        for rate in (99, 1):
            for _ in range(10):
                clock.now += 1
                bar.advance(rate * MIB)
        self.assertTrue(stream.getvalue().endswith("1.0 MiB/s  ETA 0:24"))
        for _ in range(3):
            clock.now += 1
            bar.advance(0)
        self.assertTrue(stream.getvalue().endswith("0 B/s"))
        clock.now += 1
        bar.advance(24 * MIB)
        bar.finish()
        self.assertTrue(stream.getvalue().endswith("in 0:24 (42.7 MiB/s)\n"))

    def test_long_apk_labels_fit_even_after_resizing(self):
        stream, clock = Stream(True), Clock()
        stream.fileno = lambda: 1
        label = "microG com.google.android.gms-252432034.apk"
        bar = progress.Progress(label, 100 * MIB, stream, clock)
        for width in (140, 100, 80, 60, 40, 24):
            with patch.object(os, "get_terminal_size", return_value=os.terminal_size((width, 24))):
                clock.now += 1
                bar.advance(10 * MIB)
                line = stream.getvalue().split("\r\x1b[K")[-1]
                self.assertLess(len(line), width)
                self.assertIn("10.0 MiB/s", line)
                self.assertIn("%", line)
                self.assertEqual("[" in line, width == 140)
                if width >= 80:
                    self.assertIn(label, line)
        self.assertNotIn("\n", stream.getvalue())

    def test_an_installer_that_shows_the_progress_gets_it_through_a_pipe(self):
        # BIFROST_PROGRESS=inline: the AppImage's installer turns each \r-ended line into its own bar and status line, so
        # the percentage reaches it several times a second instead of once per ten percent. No escape codes travel with
        # it: the installer writes text into a widget, not into a terminal.
        stream, clock = Stream(False), Clock()
        with patch.dict(os.environ, {"BIFROST_PROGRESS": "inline"}):
            bar = progress.Progress("image", 100 * MIB, stream, clock)
            for _ in range(25):
                clock.now += 0.25
                bar.advance(2 * MIB)
            bar.finish()
        text = stream.getvalue()
        self.assertTrue(text.startswith("\rimage  ["))
        self.assertNotIn("\x1b", text)
        self.assertEqual(text.count("\r"), 26)  # 25 live lines, then the wipe before the summary
        self.assertTrue(text.endswith("\rimage: 50.0 MiB in 0:06 (8.0 MiB/s)\n"))

    def test_a_fast_small_download_stays_quiet(self):
        for tty in (False, True):
            stream, clock = Stream(tty), Clock()
            bar = progress.Progress("header", 64 * 1024, stream, clock)
            clock.now += 0.05
            bar.advance(64 * 1024)
            bar.finish()
            self.assertEqual(stream.getvalue(), "")

    def test_unknown_size_shows_bytes_and_speed(self):
        stream, clock = Stream(False), Clock()
        bar = progress.Progress("stream", None, stream, clock)
        for _ in range(40):
            clock.now += 0.25
            bar.advance(2 * MIB)
        self.assertRegex(stream.getvalue().splitlines()[0], r"^stream  \d+\.\d MiB  8\.0 MiB/s$")
        self.assertNotIn("%", stream.getvalue())

    def test_read_returns_up_to_limit_plus_one_and_reports(self):
        stream = Stream(False)
        data = bytes(range(256)) * 4096  # 1 MiB
        self.assertEqual(progress.read(Response(data), len(data), "tool", stream=stream), data)
        self.assertEqual(len(progress.read(Response(data), len(data) - 10, "tool", stream=stream)), len(data) - 9)
        self.assertEqual(progress.read(Response(data, length=False), len(data), "tool", stream=stream), data)
        self.assertEqual(progress.content_length(Response(b"")), None)
        self.assertIn("tool: 1.0 MiB in", stream.getvalue())

    def test_copy_bytes_still_copies_exactly_and_rejects_a_short_download(self):
        data = b"android" * 300000
        sink = io.BytesIO()
        android_media.copy_bytes(io.BytesIO(data), sink, len(data))  # a local copy shows nothing
        self.assertEqual(sink.getvalue(), data)
        sink = io.BytesIO()
        android_media.copy_bytes(io.BytesIO(data), sink, len(data), "download")
        self.assertEqual(sink.getvalue(), data)
        with self.assertRaisesRegex(ValueError, "Truncated Android image"):
            android_media.copy_bytes(io.BytesIO(data[:100]), io.BytesIO(), len(data), "download")


class Server:
    """Serves `data` at /file. `ranges` False ignores Range; `cut` ends the first response after that many bytes;
    `missing` answers 404 (a mirror without the file); `delay` waits that long before each body, for a slow mirror."""

    def __init__(self, data, ranges=True, cut=None, missing=False, delay=0.0):
        self.data, self.requests = data, []
        outer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def log_message(self, *arguments):
                pass

            def do_GET(self):
                outer.requests.append(self.headers.get("Range"))
                if missing:
                    self.send_response(404)
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                match = re.fullmatch(r"bytes=(\d+)-(\d*)", self.headers.get("Range") or "")
                start = int(match.group(1)) if match and ranges else 0
                last = min(int(match.group(2)), len(data) - 1) if match and ranges and match.group(2) else len(data) - 1
                if start >= len(data):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(data)}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                self.send_response(206 if match and ranges else 200)
                if match and ranges:
                    self.send_header("Content-Range", f"bytes {start}-{last}/{len(data)}")
                body = data[start:last + 1]
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                try:
                    if delay:
                        time.sleep(delay)
                    if cut is not None and len(outer.requests) == 1:
                        self.wfile.write(body[:cut])
                        self.close_connection = True
                    else:
                        self.wfile.write(body)
                except ConnectionError:
                    pass  # the client gave up (Ctrl-C, size limit)

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        self.url = f"http://127.0.0.1:{self.httpd.server_port}/file"
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def interrupted_after(blocks):
    """An opener whose download raises KeyboardInterrupt (Ctrl-C) once `blocks` reads have returned."""
    def opener(request, timeout):
        response = urllib.request.urlopen(request, timeout=timeout)
        read, count = response.read, [0]

        def limited(amount):
            count[0] += 1
            if count[0] > blocks:
                raise KeyboardInterrupt
            return read(amount)
        response.read = limited
        return response
    return opener


DATA = bytes(range(256)) * 4096 * 3 + b"tail"  # 3 MiB and a bit: four reads of at most 1 MiB


class FetchTests(unittest.TestCase):
    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="bifrost-fetch."))
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)
        self.target = self.work / "image.zip"
        self.part = self.work / "image.zip.part"
        self.check = progress.sha256_check(hashlib.sha256(DATA).hexdigest(), "image")

    def serve(self, **options):
        server = Server(options.pop("data", DATA), **options)
        self.addCleanup(server.close)
        return server

    def fetch(self, server, **options):
        stream = options.setdefault("stream", Stream(False))
        options.setdefault("check", self.check)
        options.setdefault("pause", 0)
        progress.fetch(server.url, self.target, "image", options.pop("limit", len(DATA)), **options)
        return stream.getvalue()

    def test_a_complete_download_replaces_the_destination_and_leaves_no_part(self):
        self.fetch(self.serve())
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertFalse(self.part.exists())

    def test_ctrl_c_keeps_the_partial_file_and_the_next_run_resumes_it(self):
        server = self.serve()
        stream = Stream(False)
        with self.assertRaises(SystemExit) as raised:
            self.fetch(server, opener=interrupted_after(2), stream=stream)
        self.assertEqual(raised.exception.code, 130)
        self.assertEqual(self.part.read_bytes(), DATA[:2 * MIB])
        self.assertFalse(self.target.exists())
        self.assertIn("kept in", stream.getvalue())
        output = self.fetch(server)
        self.assertEqual(server.requests, [None, f"bytes={2 * MIB}-"])  # only the missing end was requested
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertFalse(self.part.exists())
        self.assertIn("resuming at 2.0 MiB", output)

    def test_a_server_that_ignores_range_restarts_the_download(self):
        server = self.serve(ranges=False)
        self.part.write_bytes(DATA[:MIB])
        self.fetch(server)
        self.assertEqual(self.target.read_bytes(), DATA)

    def test_a_dropped_connection_resumes_by_itself(self):
        server = self.serve(cut=MIB + 5)
        output = self.fetch(server)
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertEqual(server.requests, [None, f"bytes={MIB + 5}-"])
        self.assertIn("resuming", output)

    def test_a_part_that_already_holds_every_byte_is_finished_without_a_transfer(self):
        server = self.serve()
        self.part.write_bytes(DATA)
        self.fetch(server)
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertEqual(len(server.requests), 1)  # the 416 answer only

    def test_a_corrupt_part_is_dropped_and_downloaded_again_once(self):
        server = self.serve()
        self.part.write_bytes(b"x" * MIB)
        output = self.fetch(server)
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertEqual(server.requests, [f"bytes={MIB}-", None])
        self.assertIn("downloading it again", output)

    def test_a_download_that_fails_its_check_is_removed_and_never_installed(self):
        server = self.serve(data=DATA[:-1] + b"X")
        with self.assertRaisesRegex(ValueError, "image SHA-256 mismatch"):
            self.fetch(server)
        self.assertEqual(list(self.work.iterdir()), [])

    def test_the_size_limit_stops_the_download_and_keeps_nothing(self):
        with self.assertRaisesRegex(ValueError, "exceeds the download bound"):
            self.fetch(self.serve(), limit=MIB)
        self.assertEqual(list(self.work.iterdir()), [])

    def test_a_missing_file_is_an_error_not_a_retry(self):
        server = self.serve()
        server.url += "-missing"
        server.httpd.RequestHandlerClass.do_GET = lambda handler: handler.send_error(404)
        with self.assertRaises(urllib.error.HTTPError):
            self.fetch(server)
        self.assertEqual(list(self.work.iterdir()), [])


class FetchRangesTests(unittest.TestCase):
    """fetch_ranges: one file from several mirrors in parallel byte ranges, resumable, with a plain-URL fallback."""
    def setUp(self):
        self.work = Path(tempfile.mkdtemp(prefix="bifrost-ranges."))
        self.addCleanup(shutil.rmtree, self.work, ignore_errors=True)
        self.target = self.work / "image.img.gz"
        self.check = progress.sha256_check(hashlib.sha256(DATA).hexdigest(), "image")

    def serve(self, **options):
        server = Server(DATA, **options)
        self.addCleanup(server.close)
        return server

    def fetch(self, urls, **options):
        stream = options.setdefault("stream", Stream(False))
        options.setdefault("check", self.check)
        options.setdefault("pause", 0)
        progress.fetch_ranges(urls, self.target, "image", len(DATA), segments=4, **options)
        return stream.getvalue()

    def leftovers(self):
        return sorted(path.name for path in self.work.iterdir() if path != self.target)

    def test_live_range_meter_refreshes_while_a_read_is_blocked(self):
        clock, stream = Clock(), Stream(True)
        drawn = threading.Event()
        stream.flush = drawn.set

        def opener(request, timeout):
            clock.now += 4
            if not drawn.wait(3):
                raise AssertionError("no progress update while blocked")
            response = Response(DATA)
            response.status = 206
            response.headers["Content-Range"] = f"bytes 0-{len(DATA) - 1}/{len(DATA)}"
            return response

        progress.fetch_ranges(["https://fixture.invalid/"], self.target, "image", len(DATA),
                              segments=1, opener=opener, clock=clock, stream=stream, check=self.check)
        self.assertIn("0 B/s", stream.getvalue())
        self.assertEqual(self.target.read_bytes(), DATA)

    def test_ranges_come_from_every_mirror_and_leave_no_parts(self):
        first, second = self.serve(), self.serve()
        self.fetch([first.url, second.url])
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertEqual(self.leftovers(), [])
        for server in (first, second):
            self.assertTrue(server.requests and all(re.fullmatch(r"bytes=\d+-\d+", r) for r in server.requests))

    def test_a_mirror_without_the_file_is_skipped(self):
        self.fetch([self.serve(missing=True).url, self.serve().url])
        self.assertEqual(self.target.read_bytes(), DATA)

    def test_when_every_mirror_fails_the_fallback_url_is_used(self):
        fallback = self.serve()
        output = self.fetch([self.serve(missing=True).url], fallback=fallback.url)
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertIn("the mirrors failed", output)
        self.assertTrue(fallback.requests)

    def test_a_mirror_far_slower_than_the_fastest_gets_no_range_of_its_own(self):
        fast, slow = self.serve(), self.serve(delay=0.5)
        output = self.fetch([slow.url, fast.url])
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertEqual(len(slow.requests), 1)  # the probe only: 0.5 s for 256 KiB left it out
        self.assertGreater(len(fast.requests), len(slow.requests))
        self.assertIn("is left out", output)

    def test_a_range_left_by_an_earlier_run_is_resumed(self):
        (self.work / "image.img.gz.part.0").write_bytes(DATA[:1000])
        server = self.serve()
        output = self.fetch([server.url])
        self.assertEqual(self.target.read_bytes(), DATA)
        self.assertIn("resuming at", output)
        self.assertIn("bytes=1000-", " ".join(server.requests))


class MediaCacheTests(unittest.TestCase):
    """The image download's destination: the installer keeps it in the user's cache, so it outlives the staging tree."""

    def test_the_cache_comes_from_the_environment_when_set(self):
        with patch.dict(os.environ, {android_media.CACHE_ENV: "/tmp/bifrost-cache/media"}):
            self.assertEqual(android_media.media_cache(), Path("/tmp/bifrost-cache/media"))

    def test_the_cache_is_the_checkout_build_folder_by_default(self):
        environment = {key: value for key, value in os.environ.items() if key != android_media.CACHE_ENV}
        with patch.dict(os.environ, environment, clear=True):
            self.assertEqual(android_media.media_cache(), android_media.ROOT / "build/android-media-source")


class AndroidPackTests(unittest.TestCase):
    """Where setup takes Android's files from: our pack, or the whole image when GitHub fails or it is there already."""

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.cache = Path(directory.name)
        self.pack, self.whole = self.cache / android_media.PACK_NAME, self.cache / f"{android_media.SOURCE}.img.gz"
        texts = {"PACK": b"pack", "IMAGE": b"the whole image"}
        pins = {f"{name}_{pin}": value for name, data in texts.items()
                for pin, value in (("SIZE", len(data)), ("SHA256", hashlib.sha256(data).hexdigest()))}
        self.asked, self.github = [], True

        def fetch(urls, destination, label, size, check=None, fallback=None):
            self.asked.append(urls[0].split("/")[2])
            if urls == [android_media.PACK_URL] and not self.github:
                raise ConnectionError("no mirror sent bytes 0-1")
            destination.write_bytes(texts["PACK" if urls == [android_media.PACK_URL] else "IMAGE"])
        for change in (patch.dict(os.environ, {android_media.CACHE_ENV: directory.name}),
                       patch.multiple(android_media, **pins),
                       patch.object(android_media.download_progress, "fetch_ranges", fetch)):
            change.start()
            self.addCleanup(change.stop)

    def test_the_pack_comes_from_github_once(self):
        self.assertEqual([android_media.image_archive(None) for _ in range(2)], [self.pack] * 2)
        self.assertEqual(self.asked, ["github.com"])

    def test_the_whole_image_replaces_a_pack_that_cannot_be_downloaded(self):
        self.github = False
        self.assertEqual(android_media.image_archive(None), self.whole)
        self.assertEqual([host.endswith(".sourceforge.net") for host in self.asked], [False, True])

    def test_a_whole_image_in_the_cache_is_used_as_it_is(self):
        self.whole.write_bytes(b"the whole image")
        self.assertEqual((android_media.image_archive(None), self.asked), (self.whole, []))

    def test_a_changed_archive_is_refused(self):
        self.pack.write_bytes(b"pact")
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            android_media.image_archive(None)


if __name__ == "__main__":
    unittest.main()
