"""The pinned downloads of the Android setup: resumable, with progress (what is downloading, how much, how fast).

`fetch` keeps a partial download in `<name>.part` beside its destination, so Ctrl-C, a lost connection or a
crashed run never throws away what arrived: the next run asks the server for the rest (HTTP Range), or starts
again when the server cannot resume. The finished file is checked before it replaces the destination.
`fetch_ranges` does the same for a file of known size on several mirrors, in parallel byte ranges.

On a terminal one line updates in place, dropping the bar first when space is tight. Speed and ETA reflect
the last few seconds; the final summary uses the average for the whole transfer:

    Android 15 system image  [=========>          ]  47%  345.1/734.0 MiB  18.4 MiB/s  ETA 0:21

When output is piped (a log, CI) it prints a line every 10 percent instead, and nothing for a download that
finishes in under two seconds. A finished download that took a second or more, or is at least 1 MiB, always
leaves a one-line summary. Everything goes to stderr.

A caller that draws the progress itself sets `BIFROST_PROGRESS=inline` (the AppImage's installer does, and it turns
each `\r`-ended line into its own bar): the in-place line is then written through the pipe as well.
"""
from collections import deque
import hashlib
import http.client
import os
from pathlib import Path
import re
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

BAR = 20
RETRIES = 3  # attempts in a row that bring no new bytes before a failure is reported
RETRY_CODES = (429, 500, 502, 503, 504)
# The mirrors are ranked before the ranges start: each is asked for PROBE_BYTES in the middle of the file, where most
# of a long download happens. SourceForge throttles one mirror far below the others at times, and an equal share for
# every mirror then leaves the whole download waiting on that one, whose ranges finish last.
PROBE_BYTES = 256 * 1024
PROBE_TIMEOUT = 10  # seconds; a mirror that cannot answer a probe in this time is not used for a range
PROBE_SLOWDOWN = 2.0  # a mirror slower than the fastest by more than this gets no range of its own


def announce(title):
    """Say in a few plain words what the setup does from here on. The installer's window and the app library's setup show
    the title of a "== " line as the current step, so call this where the work starts, never for work that is skipped."""
    print("== " + title, flush=True)


def format_size(count):
    for unit, factor in (("GiB", 1 << 30), ("MiB", 1 << 20), ("KiB", 1 << 10)):
        if count >= factor:
            return f"{count / factor:.1f} {unit}"
    return f"{count} B"


def format_time(seconds):
    minutes, seconds = divmod(int(seconds + 0.5), 60)
    hours, minutes = divmod(minutes, 60)
    return f"{hours}:{minutes:02d}:{seconds:02d}" if hours else f"{minutes}:{seconds:02d}"


class Progress:
    """Counts bytes of one download. `total` is the expected size, or None when it is not known."""

    def __init__(self, label, total=None, stream=None, clock=time.monotonic, resumed=0):
        self.label, self.total = label, total or None
        self.stream = stream if stream is not None else sys.stderr
        self.tty = bool(getattr(self.stream, "isatty", lambda: False)())
        # One in-place line over a pipe, for a caller that shows it: the installers read `\r`-ended updates.
        self.live = self.tty or os.environ.get("BIFROST_PROGRESS") == "inline"
        self.clock = clock
        self.start = self.drawn = clock()
        self.resumed = self.done = resumed  # bytes already on disk count towards the total, not the speed
        self.next_percent = resumed * 100 // self.total // 10 * 10 + 10 if self.total and resumed else 10
        self.inline = False
        self.samples = deque([(self.start, resumed)])

    def sample(self, now):
        # Keep an anchor just before the three-second window, not one entry per block.
        if now - self.samples[-1][0] >= 0.2:
            self.samples.append((now, self.done))
        while len(self.samples) > 1 and self.samples[1][0] <= now - 3:
            self.samples.popleft()

    def speed(self, now):
        start, count = self.samples[0]
        return (self.done - count) / (now - start) if now > start else 0.0

    def columns(self):
        # A carriage return only erases the current physical row, not earlier wrapped rows.
        try:
            width = os.get_terminal_size(self.stream.fileno()).columns
        except (AttributeError, OSError, ValueError):
            width = 0
        return max(1, (width or 80) - 1)

    def fit(self, *variants):
        """Prefer full detail, then abbreviate the (ASCII) download label on narrow terminals."""
        width = self.columns()
        for detail in variants:
            if len(self.label) + len(detail) <= width:
                return self.label + detail
        detail = variants[-1]
        room = width - len(detail)
        if room < 5:
            return detail.lstrip()[:width]
        return self.label[:room - 3] + "..." + detail

    def line(self, now):
        speed = self.speed(now)
        rate = f"{format_size(int(speed))}/s"
        if not self.total:
            text = f"  {format_size(self.done)}  {rate}"
            return self.fit(text) if self.tty else self.label + text
        fraction = min(1.0, self.done / self.total)
        eta = f"  ETA {format_time((self.total - self.done) / speed)}" if speed > 0 and now - self.start >= 1 else ""
        text = f"{format_size(self.done)}/{format_size(self.total)}  {rate}{eta}"
        if not self.live:
            return f"{self.label}: {int(fraction * 100)}%  {text}"
        filled = int(fraction * BAR)
        bar = "=" * max(0, filled - 1) + (">" if 0 < filled < BAR else "=" if filled else "") + " " * (BAR - filled)
        percent = f"{int(fraction * 100):3d}%"
        full = f"  [{bar}] {percent}  {text}"
        if not self.tty:  # AppImage parses the full bar through a pipe.
            return self.label + full
        return self.fit(full, f"  {percent}  {text}", f"  {percent}  {rate}{eta}", f"  {percent}  {rate}")

    def advance(self, count):
        self.done += count
        now = self.clock()
        self.sample(now)
        if self.live:
            if now - self.drawn >= 0.2:
                self.drawn = now
                self.stream.write(("\r\x1b[K" if self.tty else "\r") + self.line(now))
                self.stream.flush()
                self.inline = True
        elif now - self.start >= 2:
            if self.total:
                if self.done * 100 >= self.total * self.next_percent:
                    while self.done * 100 >= self.total * self.next_percent:
                        self.next_percent += 10
                    self.stream.write(self.line(now) + "\n")
                    self.stream.flush()
            elif now - self.drawn >= 5:
                self.drawn = now
                self.stream.write(self.line(now) + "\n")
                self.stream.flush()

    def clear(self):
        """Wipe the in-place line, before something else is printed."""
        if self.inline:
            self.stream.write("\r\x1b[K" if self.tty else "\r")
            self.stream.flush()

    def finish(self):
        now = self.clock()
        elapsed = now - self.start
        self.clear()
        if self.inline or elapsed >= 1 or self.done >= 1 << 20:
            rate = f" ({format_size(int((self.done - self.resumed) / elapsed))}/s)" if elapsed >= 1 else ""
            summary = f": {format_size(self.done)} in {format_time(elapsed)}{rate}"
            self.stream.write((self.fit(summary) if self.tty else self.label + summary) + "\n")
        self.stream.flush()


def content_length(response):
    try:
        value = int(response.headers.get("Content-Length", ""))
    except (AttributeError, TypeError, ValueError):
        return None
    return value if value > 0 else None


def read(response, limit, label, **options):
    """Up to limit + 1 bytes of `response` (so a caller can tell it was too long), with progress."""
    total = content_length(response)
    progress = Progress(label, min(total, limit + 1) if total else None, **options)
    chunks, count = [], 0
    while count <= limit:
        block = response.read(min(1 << 20, limit + 1 - count))
        if not block:
            break
        chunks.append(block)
        count += len(block)
        progress.advance(len(block))
    progress.finish()
    return b"".join(chunks)


def sha256_check(expected, what):
    """A `fetch` check: the file's SHA-256 must be `expected`, else ValueError naming `what`."""
    def check(path):
        digest = hashlib.sha256()
        with open(path, "rb") as stream:
            for block in iter(lambda: stream.read(1 << 20), b""):
                digest.update(block)
        if digest.hexdigest() != expected:
            raise ValueError(f"{what} SHA-256 mismatch")
    return check


def _size(path):
    try:
        return path.stat().st_size
    except FileNotFoundError:
        return 0


def _content_range(value):
    """(first byte, total or None) of a `Content-Range: bytes a-b/total` or `bytes */total` header; None if absent."""
    match = re.fullmatch(r"\s*bytes\s+(?:(\d+)-\d+|\*)/(\d+|\*)\s*", value or "")
    if not match:
        return None
    return (int(match.group(1)) if match.group(1) else None), (int(match.group(2)) if match.group(2) != "*" else None)


class _Restart(Exception):
    """The partial file is unusable and has been removed; start again from the first byte."""


def _transfer(url, part, label, limit, opener, timeout, stream, clock):
    """Append what the server sends to `part` (from its current size on); returns once the body is complete.

    The result is how many bytes of an earlier run were kept (0 when the file was started again)."""
    offset = _size(part)
    headers = {"Range": f"bytes={offset}-"} if offset else {}
    try:
        response = opener(urllib.request.Request(url, headers=headers), timeout=timeout)
    except urllib.error.HTTPError as error:
        total = _content_range(error.headers.get("Content-Range")) if error.code == 416 and offset else None
        error.close()
        if total is None:
            raise
        if total[1] == offset:
            return offset  # an earlier run already received every byte
        part.unlink()  # longer or shorter than the file now on the server
        raise _Restart() from None
    with response:
        status, length = getattr(response, "status", 200), content_length(response)
        position = _content_range(response.headers.get("Content-Range")) if status == 206 else None
        if offset and not (position and position[0] == offset):
            if status == 206:
                part.unlink()  # some other range than the one asked for
                raise _Restart()
            offset = 0  # the server cannot resume and sent the whole file again
        if position:
            total = position[1] or (position[0] + length if length else None)
        else:
            total = length
        if total and total > limit:
            part.unlink(missing_ok=True)
            raise ValueError(f"{label} exceeds the download bound")
        progress = Progress(label, total, stream=stream, clock=clock, resumed=offset)
        if offset:
            stream.write(f"{label}: resuming at {format_size(offset)}\n")
        with open(part, "ab" if offset else "wb") as output:
            try:
                while True:
                    block = response.read(1 << 20)
                    if not block:
                        break
                    output.write(block)
                    progress.advance(len(block))
                    if progress.done > limit:
                        raise ValueError(f"{label} exceeds the download bound")
            except ValueError:
                output.close()
                part.unlink(missing_ok=True)
                raise
            except BaseException:
                progress.clear()
                raise
        if total and progress.done < total:
            progress.clear()
            raise ConnectionError(f"{label}: the connection closed after {format_size(progress.done)} "
                                  f"of {format_size(total)}")
        progress.finish()
        return offset


def fetch(url, destination, label, limit, check=None, opener=None, timeout=60, stream=None, clock=time.monotonic,
          pause=1.0):
    """Download `url` to `destination`, resuming from `<destination>.part` when an earlier run left one.

    The partial file survives Ctrl-C (which exits with status 130 after saying so), errors and a dropped
    connection (retried here, resuming, up to RETRIES times in a row without new bytes). Only a download that
    is complete and passes `check(path)` (raise to reject) replaces `destination`; a rejected file is removed,
    and when it was built on resumed bytes the download is tried once more from the start. `limit` bounds the
    file size. Returns `destination`."""
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    part = destination.with_name(destination.name + ".part")
    opener = opener or urllib.request.urlopen
    stream = stream if stream is not None else sys.stderr
    reused, restarted, failures = False, False, RETRIES
    while True:
        before = _size(part)
        try:
            reused = _transfer(url, part, label, limit, opener, timeout, stream, clock) > 0 or reused
        except KeyboardInterrupt:
            stream.write(f"\n{label}: interrupted with {format_size(_size(part))} kept in {part}; "
                         "run the same command again to resume\n")
            stream.flush()
            raise SystemExit(130) from None
        except _Restart:
            reused = False
            continue
        except (OSError, http.client.HTTPException) as error:
            if isinstance(error, urllib.error.HTTPError) and error.code not in RETRY_CODES:
                raise
            failures = RETRIES if _size(part) > before else failures - 1
            if failures <= 0:
                stream.write(f"{label}: failed with {format_size(_size(part))} kept in {part}; "
                             "run the same command again to resume\n")
                raise
            stream.write(f"{label}: {error}; resuming\n")
            time.sleep(pause)
            continue
        if check:
            try:
                check(part)
            except Exception:
                part.unlink(missing_ok=True)
                if not reused or restarted:
                    raise
                restarted, reused = True, False
                stream.write(f"{label}: the resumed download failed its check; downloading it again\n")
                continue
        part.replace(destination)
        return destination


def _probe(url, offset, end, opener, timeout):
    """Bytes per second `url` sends for the range [offset, end), or 0 when it cannot serve one."""
    if end <= offset:
        return 0.0
    started, count = time.monotonic(), 0
    try:
        request = urllib.request.Request(url, headers={"Range": f"bytes={offset}-{end - 1}"})
        with opener(request, timeout=min(timeout, PROBE_TIMEOUT)) as response:
            position = _content_range(response.headers.get("Content-Range"))
            if getattr(response, "status", 200) != 206 or not position or position[0] != offset:
                return 0.0
            while count < end - offset:
                block = response.read(min(1 << 20, end - offset - count))
                if not block:
                    break
                count += len(block)
    except (OSError, http.client.HTTPException):
        return 0.0
    elapsed = time.monotonic() - started
    return count / elapsed if count and elapsed > 0 else 0.0


def _rank_mirrors(urls, size, opener, timeout):
    """The mirrors fastest first, with their measured rates.

    Each is asked for the middle `PROBE_BYTES` in parallel, so ranking costs one probe's time. A mirror that fails its
    probe sorts last; it is still tried when the others stop sending bytes."""
    offset = size // 2
    end = min(size, offset + PROBE_BYTES)
    rates = {}

    def probe(url):
        rates[url] = _probe(url, offset, end, opener, timeout)

    threads = [threading.Thread(target=probe, args=(url,), daemon=True) for url in urls]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    return sorted(urls, key=lambda url: -rates.get(url, 0.0)), rates


def _fetch_range(urls, first, path, start, end, size, opener, timeout, progress, lock, stop, pause):
    """Fill `path` with bytes [start, end) of the file, resuming from its current size, trying `urls` in turn from
    `urls[first]`. Gives up after RETRIES attempts in a row on every mirror that bring no new bytes."""
    attempts, mirror = 0, first
    while _size(path) < end - start:
        if stop.is_set():
            return
        if attempts >= RETRIES * len(urls):
            raise ConnectionError(f"no mirror sent bytes {start}-{end - 1}")
        url, offset = urls[mirror % len(urls)], start + _size(path)
        before = offset
        try:
            request = urllib.request.Request(url, headers={"Range": f"bytes={offset}-{end - 1}"})
            with opener(request, timeout=timeout) as response:
                position = _content_range(response.headers.get("Content-Range"))
                if getattr(response, "status", 200) != 206 or not position or position[0] != offset \
                        or position[1] not in (None, size):
                    raise ConnectionError(f"{url} did not send the requested range")
                with open(path, "ab") as output:
                    while offset < end and not stop.is_set():
                        block = response.read(min(1 << 20, end - offset))
                        if not block:
                            break
                        output.write(block)
                        offset += len(block)
                        with lock:
                            progress.advance(len(block))
        except (OSError, http.client.HTTPException):
            pass
        if offset > before:
            attempts = 0
        else:
            attempts, mirror = attempts + 1, mirror + 1
            time.sleep(pause)


def fetch_ranges(urls, destination, label, size, check=None, fallback=None, opener=None, timeout=60, stream=None,
                 clock=time.monotonic, pause=1.0, segments=8):
    """Download a file of known `size` from mirrors in `segments` parallel byte ranges, then check it and replace
    `destination` as `fetch` does.

    `urls` are mirrors of one file. They are probed with a short range first: the ranges start on the fastest ones,
    and a mirror measured far slower than the fastest gets none of its own (it stays as a fallback for one that
    fails). Each range is kept in `<destination>.part.<n>`, so Ctrl-C or a failure loses nothing and the next run
    resumes every range. A server that throttles one long connection still fills several at once. When some range
    cannot be completed from any mirror, `fallback` (one URL, if given) is downloaded with `fetch` instead. A file
    that fails `check` is removed with its ranges and downloaded once more from the start. Returns `destination`."""
    destination = Path(destination)
    destination.parent.mkdir(parents=True, exist_ok=True)
    opener = opener or urllib.request.urlopen
    stream = stream if stream is not None else sys.stderr
    step = -(-size // segments)
    spans = [(start, min(size, start + step)) for start in range(0, size, step)]
    parts = [destination.with_name(f"{destination.name}.part.{index}") for index in range(len(spans))]
    part = destination.with_name(destination.name + ".part")
    # A slow mirror would carry an equal share of the file and then be the last thing the download waits for, so the
    # ranges are placed after the mirrors are measured. `order` is also how a failed range fails over: fastest first.
    order, targets = list(urls), list(urls)
    if len(urls) > 1:
        ranked, rates = _rank_mirrors(urls, size, opener, timeout)
        fastest = max(rates.values())
        chosen = [url for url in ranked if rates[url] and rates[url] * PROBE_SLOWDOWN >= fastest]
        order = ranked
        if chosen:
            targets = chosen
            left_out = len(order) - len(chosen)
            if left_out:
                stream.write(f"{label}: {urllib.parse.urlsplit(chosen[0]).netloc} is the fastest mirror "
                             f"({format_size(int(rates[chosen[0]]))}/s); the {left_out} slower "
                             f"mirror{'s' if left_out > 1 else ''} {'are' if left_out > 1 else 'is'} left out\n")
    starts = {url: index for index, url in enumerate(order)}
    restarted = False
    while True:
        for path, (start, end) in zip(parts, spans):
            if _size(path) > end - start:
                path.unlink()
        kept = sum(_size(path) for path in parts)
        progress, lock, stop, errors = Progress(label, size, stream=stream, clock=clock, resumed=kept), \
            threading.Lock(), threading.Event(), []
        if kept:
            stream.write(f"{label}: resuming at {format_size(kept)}\n")

        def run(index):
            try:
                _fetch_range(order, starts[targets[index % len(targets)]], parts[index], *spans[index], size, opener,
                             timeout, progress, lock, stop, pause)
            except Exception as error:
                errors.append(error)
        threads = [threading.Thread(target=run, args=(index,), daemon=True) for index in range(len(spans))]
        for thread in threads:
            thread.start()
        try:
            for thread in threads:
                while thread.is_alive():
                    thread.join(0.2)
                    if progress.live and thread.is_alive():
                        # A slow final mirror can stop delivering complete blocks for seconds.
                        with lock:
                            progress.advance(0)
        except KeyboardInterrupt:
            stop.set()
            progress.clear()
            stream.write(f"\n{label}: interrupted with {format_size(sum(_size(path) for path in parts))} kept in "
                         f"{parts[0].parent}; run the same command again to resume\n")
            stream.flush()
            raise SystemExit(130) from None
        if errors:
            progress.clear()
            if fallback is None:
                raise errors[0]
            stream.write(f"{label}: the mirrors failed ({errors[0]}); downloading from {fallback}\n")
            return fetch(fallback, destination, label, size, check=check, opener=opener, timeout=timeout,
                         stream=stream, clock=clock, pause=pause)
        progress.finish()
        with open(part, "wb") as output:
            for path in parts:
                with open(path, "rb") as source:
                    while block := source.read(1 << 20):
                        output.write(block)
        for path in parts:
            path.unlink()
        if check:
            try:
                check(part)
            except Exception:
                part.unlink(missing_ok=True)
                if restarted:
                    raise
                restarted = True
                stream.write(f"{label}: the download failed its check; downloading it again\n")
                continue
        part.replace(destination)
        return destination
