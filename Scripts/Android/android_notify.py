"""Show an Android app's notifications on the desktop through org.freedesktop.Notifications, and tell the app what the user
does with them.

The app is untrusted, so everything it supplies is cleaned here before it reaches the desktop: no control, format or
surrogate characters (a right-to-left override can spoof), lengths capped, markup escaped. A notification is shown only
while the app's saved Notifications setting is allow (`allowed`), and a flood is cut: one send per notification a second
(the latest update wins), ten shown at a time, thirty sends a minute. A missing session bus or notification service
reports one line and, after three failures in a row, turns the notifier off for the session."""
import os
import threading
import time
import unicodedata
from collections import deque

from desktop_bus import Bus

SERVICE = "org.freedesktop.Notifications"
OBJECT = "/org/freedesktop/Notifications"
TITLE_MAX, BODY_MAX, LABEL_MAX = 128, 1024, 64
BUTTON_MAX, MAX_BUTTONS = 40, 3   # Android shows three buttons at most
MAX_ANSWERS = 16         # clicks and dismissals the app has not fetched yet
ANSWERS_AT_ONCE = 4      # an answer is under 2 kB, and the app takes replies of 8192 bytes
MAX_TOKEN = 512          # an activation token
DISMISSED = 2            # the NotificationClosed reason for the user taking it away
MIN_INTERVAL = 1.0       # seconds between two sends for one notification
MAX_SHOWN = 10           # notifications on screen at once
MAX_PER_MINUTE = 30      # sends a minute
MAX_EXPIRE_MS = 3600000
FAILURES_BEFORE_OFF = 3
CALL_TIMEOUT = 3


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
    only queue, and a thread of the notifier's own (or `process`, for a test) does the work. `answers` returns what the
    user did since the last call: a click, a button or a dismissal."""

    def __init__(self, label, package, icon=None, allowed=None, connect=None, clock=time.monotonic,
                 report=None, environment=None, threaded=True, entry=None):
        self.label = clean(label or "", LABEL_MAX) or package
        self.icon, self.entry = icon, entry
        self.allowed = allowed or (lambda: True)
        self.connect = connect or (lambda signal: Bus(signal, environment, CALL_TIMEOUT))
        self.clock = clock
        self.report = report or (lambda line: print(line, flush=True))
        self.threaded = threaded
        self.wake = threading.Condition()
        self.inbox, self.stopped, self.thread = deque(), False, None
        self.pending, self.shown, self.sent = {}, {}, deque()
        self.failures, self.off, self.reported = 0, False, False
        self.bus, self.service, self.buttons_shown = None, None, False
        self.tokens, self.answered = {}, deque(maxlen=MAX_ANSWERS)

    # What the supervisor calls: validated by the caller, cleaned here, and never waiting for the desktop.
    def post(self, key, title, text, importance, timeout, actions=()):
        summary, body = clean(title, TITLE_MAX), clean(text, BODY_MAX, newlines=True)
        if not summary and not body:
            return
        # Android's MIN and LOW importance are quiet: a low urgency. Nothing is ever critical, which a server may never expire.
        urgency = 0 if importance <= 2 else 1
        expire = min(timeout, MAX_EXPIRE_MS) if timeout > 0 else -1
        buttons = tuple(clean(label, BUTTON_MAX) or "…" for label in actions[:MAX_BUTTONS])
        self.enqueue(("show", key, summary or self.label, markup(body), urgency, expire, buttons, tuple(actions[:MAX_BUTTONS])))

    def cancel(self, key):
        self.enqueue(("cancel", key))

    def cancel_all(self, package):
        self.enqueue(("cancel_all", package))

    def answers(self):
        """What the user did, oldest first and a few at a time: dicts with the notification's package, id and tag, an `action` (open, button or
        dismiss), for a button its `index` and `label` as the app sent it, and the desktop's `activation` token if it gave one."""
        with self.wake:
            return [self.answered.popleft() for _ in range(min(ANSWERS_AT_ONCE, len(self.answered)))]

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
        self.disconnect()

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
            elif event[0] == "signal":
                self.answer(*event[1:])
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
        content = event[2:]
        summary, body, urgency, expire, buttons, labels = content
        shown = self.shown.get(key)
        if shown and shown["content"] == content:
            return   # the app posted the same thing again
        while self.sent and now - self.sent[0] >= 60:
            self.sent.popleft()
        if len(self.sent) >= MAX_PER_MINUTE:
            return
        if shown is None and len(self.shown) >= MAX_SHOWN:
            self.dismiss(min(self.shown, key=lambda other: self.shown[other]["sent"]))
        # Resident: the desktop keeps it after a click or a button, as Android does, and KDE keeps it working in its history.
        # The app takes it off when it should go.
        hints = {"urgency": ("y", urgency), "resident": ("b", True)}
        if self.entry: hints["desktop-entry"] = ("s", self.entry)
        icon = str(self.icon) if self.icon and os.path.isfile(self.icon) else ""
        if not self.connected():
            return
        actions = [part for index, label in enumerate(buttons) for part in (str(index), label)]
        actions = ["default", "Open", *actions] if self.buttons_shown else []
        reply = self.call("Notify", "susssasa{sv}i", self.label, shown["id"] if shown else 0, icon, summary, body, actions,
                          hints, expire)
        if reply is None:
            return
        self.sent.append(now)
        self.shown[key] = dict(id=reply[0], content=content, labels=labels, sent=now)

    def answer(self, sender, member, arguments):
        """A signal of the notification service: what the user did with one of this session's notifications."""
        if sender != self.service or len(arguments) != 2:
            return   # any program on the bus can send a signal to this connection
        number, detail = arguments
        key = next((key for key, shown in self.shown.items() if shown["id"] == number), None)
        if key is None:
            return
        answer = dict(package=key[0], id=key[1], tag=key[2])
        if member == "ActivationToken" and isinstance(detail, str) and detail.isascii() and 0 < len(detail) <= MAX_TOKEN:
            self.tokens[number] = detail
            return
        if member == "NotificationClosed":
            del self.shown[key]
            self.tokens.pop(number, None)
            if detail != DISMISSED:
                return   # it ran out, say: the user has not decided anything, and the app may still update it
            answer["action"] = "dismiss"
        elif member == "ActionInvoked":
            labels = self.shown[key]["labels"]
            if detail == "default":
                answer["action"] = "open"
            elif isinstance(detail, str) and detail.isdecimal() and int(detail) < len(labels):
                answer.update(action="button", index=int(detail), label=labels[int(detail)])
            else:
                return
            if token := self.tokens.pop(number, None): answer["activation"] = token
        else:
            return
        with self.wake:
            self.answered.append(answer)

    def dismiss(self, key):
        """Take a notification off the desktop; False when the desktop's service did not answer."""
        shown = self.shown.pop(key, None)
        if shown and shown["id"] and not self.off:
            self.tokens.pop(shown["id"], None)
            return self.connected() and self.call("CloseNotification", "u", shown["id"]) is not None
        return True

    def permitted(self):
        try:
            return bool(self.allowed())
        except Exception:
            return False

    def connected(self):
        """Connect to the desktop if need be, and learn what its service can do."""
        if self.bus is not None:
            return True
        try:
            self.bus = self.connect(lambda sender, path, interface, member, arguments:
                                    interface == SERVICE and self.enqueue(("signal", sender, member, arguments)))
            self.bus.listen(SERVICE, OBJECT, SERVICE)
            capabilities, self.service = self.bus.call(SERVICE, OBJECT, SERVICE, "GetCapabilities")
            self.buttons_shown = "actions" in capabilities[0]
        except (OSError, ValueError, LookupError) as error:
            self.disconnect()
            self.failed(str(error)[:200])
            return False
        return True

    def disconnect(self):
        if self.bus is not None: self.bus.close()
        self.bus = None

    def call(self, method, signature, *arguments):
        """The reply of a method of the notification service, or None after a failure."""
        try:
            reply, self.service = self.bus.call(SERVICE, OBJECT, SERVICE, method, signature, arguments)
        except (OSError, ValueError) as error:
            if self.bus.ended: self.disconnect()   # only then: GNOME drops what this connection has shown
            self.failed(str(error)[:200])
            return None
        self.failures = 0
        return reply

    def failed(self, reason):
        self.failures += 1
        if not self.reported:
            self.reported = True
            self.report("ASGARD_NOTIFY_UNAVAILABLE " + reason)
        if self.failures >= FAILURES_BEFORE_OFF and not self.off:
            self.off = True
            self.report("ASGARD_NOTIFY_OFF")
