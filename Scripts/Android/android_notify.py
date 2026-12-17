"""Show an Android app's notifications on the desktop through org.freedesktop.Notifications, with `busctl`.

The app is untrusted, so everything it supplies is cleaned here before it reaches the desktop: no control, format or
surrogate characters (a right-to-left override can spoof), lengths capped, markup escaped, and every value goes to
`busctl` as its own argument, never through a shell. A notification is shown only while the app's saved Notifications
setting is allow (`allowed`), and a flood is cut: one send per notification a second (the latest update wins), ten shown
at a time, thirty sends a minute. A missing `busctl` or notification service reports one line and, after three failures
in a row, turns the notifier off for the session."""
import json
import os
import shutil
import subprocess
import threading
import time
import unicodedata
from collections import deque

SERVICE = "org.freedesktop.Notifications"
OBJECT = "/org/freedesktop/Notifications"
TITLE_MAX, BODY_MAX, LABEL_MAX = 128, 1024, 64
MIN_INTERVAL = 1.0       # seconds between two sends for one notification
MAX_SHOWN = 10           # notifications on screen at once
MAX_PER_MINUTE = 30      # sends a minute
MAX_EXPIRE_MS = 3600000
FAILURES_BEFORE_OFF = 3
CALL_TIMEOUT = 5


def clean(text, limit, newlines=False):
    """Text an app supplied, fit to show: tabs and (unless `newlines`) line breaks become spaces, every other control,
    format or surrogate character goes, and what is left is cut to `limit` characters."""
    if not isinstance(text, str):
        return ""
    text = text.replace("\r\n", "\n").replace("\r", "\n")
    kept = []
    for char in text:
        if char == "\n" and newlines:
            kept.append(char)
        elif char in "\n\t":
            kept.append(" ")
        elif not unicodedata.category(char).startswith("C"):
            kept.append(char)
    text = "".join(kept).strip()
    return text if len(text) <= limit else text[:limit - 1] + "…"


def markup(text):
    """A body's text as the specification's markup: nothing the app wrote is a tag or a link."""
    return text.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")


class Notifier:
    """One app session's notifications on the desktop. Keys are (package, id, tag); `post`, `cancel` and `cancel_all`
    only queue, and a thread of the notifier's own (or `process`, for a test) does the work."""

    def __init__(self, label, package, icon=None, allowed=None, run=None, which=shutil.which, clock=time.monotonic,
                 report=None, environment=None, threaded=True, entry=None):
        self.label = clean(label or "", LABEL_MAX) or package
        self.icon, self.entry = icon, entry
        self.allowed = allowed or (lambda: True)
        self.run, self.which, self.clock = run or self.execute, which, clock
        self.report = report or (lambda line: print(line, flush=True))
        self.environment, self.threaded = environment, threaded
        self.wake = threading.Condition()
        self.inbox, self.stopped, self.thread = deque(), False, None
        self.pending, self.shown, self.sent = {}, {}, deque()
        self.failures, self.off, self.reported = 0, False, False

    # What the supervisor calls: validated by the caller, cleaned here, and never waiting for the desktop.
    def post(self, key, title, text, importance, timeout):
        summary, body = clean(title, TITLE_MAX), clean(text, BODY_MAX, newlines=True)
        if not summary and not body:
            return
        # Android's MIN and LOW importance are quiet: a low urgency. Nothing is ever critical, which a server may never expire.
        urgency = 0 if importance <= 2 else 1
        expire = min(timeout, MAX_EXPIRE_MS) if timeout > 0 else -1
        self.enqueue(("show", key, summary or self.label, markup(body), urgency, expire))

    def cancel(self, key):
        self.enqueue(("cancel", key))

    def cancel_all(self, package):
        self.enqueue(("cancel_all", package))

    def close(self):
        """Stop, and take the session's notifications off the desktop."""
        with self.wake:
            self.stopped = True
            self.wake.notify_all()
        if self.thread is not None:
            self.thread.join(timeout=CALL_TIMEOUT)
        for key in list(self.shown):
            if not self.dismiss(key):
                break   # the desktop's service is gone: do not hold the session's end for each one

    def enqueue(self, event):
        with self.wake:
            if self.stopped or self.off:
                return
            self.inbox.append(event)
            if self.threaded and self.thread is None:
                self.thread = threading.Thread(target=self.loop, name="AsgardNotifier", daemon=True)
                self.thread.start()
            self.wake.notify()

    def loop(self):
        delay = None
        while True:
            with self.wake:
                if not self.inbox and not self.stopped:
                    self.wake.wait(delay)
                if self.stopped:
                    return
            delay = self.process()

    def process(self):
        """Handle what has arrived and send what is due. Returns the seconds until a held update is due, or None."""
        with self.wake:
            events = list(self.inbox)
            self.inbox.clear()
        for event in events:
            if event[0] == "show":
                self.pending[event[1]] = event
            elif event[0] == "cancel":
                self.pending.pop(event[1], None)
                self.dismiss(event[1])
            else:
                for key in [key for key in (*self.pending, *self.shown) if key[0] == event[1]]:
                    self.pending.pop(key, None)
                    self.dismiss(key)
        now, wait = self.clock(), None
        for key, event in list(self.pending.items()):
            due = self.shown[key]["sent"] + MIN_INTERVAL if key in self.shown else now
            if now >= due:
                del self.pending[key]
                self.show(key, event, now)
            else:
                wait = due - now if wait is None else min(wait, due - now)
        return wait

    def show(self, key, event, now):
        if self.off or not self.permitted():
            return
        _, _, summary, body, urgency, expire = event
        shown = self.shown.get(key)
        if shown and (shown["summary"], shown["body"], shown["urgency"], shown["expire"]) == (summary, body, urgency, expire):
            return   # the app posted the same thing again
        while self.sent and now - self.sent[0] >= 60:
            self.sent.popleft()
        if len(self.sent) >= MAX_PER_MINUTE:
            return
        if shown is None and len(self.shown) >= MAX_SHOWN:
            self.dismiss(min(self.shown, key=lambda other: self.shown[other]["sent"]))
        hints = [("urgency", "y", str(urgency))] + ([("desktop-entry", "s", self.entry)] if self.entry else [])
        icon = str(self.icon) if self.icon and os.path.isfile(self.icon) else ""
        arguments = ["Notify", "susssasa{sv}i", self.label, str(shown["id"] if shown else 0), icon, summary, body,
                     "0", str(len(hints)), *(part for hint in hints for part in hint), str(expire)]
        reply = self.call(*arguments)
        if reply is None:
            return
        try:
            number = int(json.loads(reply)["data"][0])
        except (ValueError, KeyError, IndexError, TypeError):
            number = None   # shown, but there is no id to replace or close it by
        self.sent.append(now)
        self.shown[key] = dict(id=number, summary=summary, body=body, urgency=urgency, expire=expire, sent=now)

    def dismiss(self, key):
        """Take a notification off the desktop; False when the desktop's service did not answer."""
        shown = self.shown.pop(key, None)
        if shown and shown["id"] and not self.off:
            return self.call("CloseNotification", "u", str(shown["id"])) is not None
        return True

    def permitted(self):
        try:
            return bool(self.allowed())
        except Exception:
            return False

    def call(self, *arguments):
        """The reply of a method call on the notification service, or None after a failure."""
        busctl = self.which("busctl") or "busctl"
        # `--` first: a value that starts with a dash (an app's title, a negative expire time) is not an option.
        command = [busctl, "--user", "--json=short", f"--timeout={CALL_TIMEOUT - 2}", "--", "call", SERVICE, OBJECT, SERVICE,
                   *arguments]
        try:
            result = self.run(command)
            if result.returncode != 0:
                lines = (result.stderr or "").strip().splitlines()
                raise OSError(lines[0][:200] if lines else "busctl failed")
        except (OSError, subprocess.SubprocessError) as error:
            self.failed(str(error)[:200])
            return None
        self.failures = 0
        return result.stdout

    def failed(self, reason):
        self.failures += 1
        if not self.reported:
            self.reported = True
            self.report("ASGARD_NOTIFY_UNAVAILABLE " + reason)
        if self.failures >= FAILURES_BEFORE_OFF and not self.off:
            self.off = True
            self.report("ASGARD_NOTIFY_OFF")

    def execute(self, command):
        return subprocess.run(command, capture_output=True, text=True, timeout=CALL_TIMEOUT, env=self.environment,
                              stdin=subprocess.DEVNULL)
