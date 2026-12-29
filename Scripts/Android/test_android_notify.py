#!/usr/bin/env python3
"""An Android app's notifications reach the desktop cleaned, limited and only while its setting says allow, and what the user
does with them reaches the app.

`FrameworkNotificationRelay` sends each notification an app posts to the supervisor (`ProcessHost` `notify` and
`notify_cancel`), and `android_notify.Notifier` shows it through org.freedesktop.Notifications. The app is untrusted, so
these tests drive the notifier with a stand-in for the bus (what it sends, when, and what it refuses), the supervisor's
operations over their real socket, and `desktop_bus` against a private bus daemon: the call read back by `busctl`, and a
stand-in service (`FakeDesktop`) that answers and sends the signals (skipped without `busctl` and `dbus-daemon`). The guest
side is checked by `test_android_framework.py` (`ManagedServiceBatch`: HOST_NOTIFICATIONS_RELAYED) and `test_android_package.py`
(`ManagedNotifications`). Nothing here talks to the desktop's own notification service.
"""
import json
import os
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_notify
import android_processes
import desktop_bus

KEY = ("org.bifrost.fixture", 7, None)
ENTRY = "asgard-org.bifrost.fixture"


class Desktop:
    """A stand-in for the bus and its notification service: records each command and answers Notify with a new id."""
    NAME = ":1.5"

    def __init__(self, capabilities=("body", "actions")):
        self.commands, self.next_id, self.failure, self.ended = [], 40, None, False
        self.capabilities, self.attempts, self.closed = list(capabilities), 0, 0

    def connect(self, signal):
        self.attempts += 1
        self.signal = signal
        if self.failure: raise OSError(self.failure)
        return self

    def listen(self, sender, path, interface): pass

    def close(self): self.closed += 1

    def call(self, service, path, interface, method, signature="", arguments=()):
        if method == "GetCapabilities": return [self.capabilities], self.NAME
        self.commands.append((method, *arguments))
        if self.failure: raise OSError(self.failure)
        self.next_id += method == "Notify"
        return [self.next_id - 1] if method == "Notify" else [], self.NAME

    def user(self, member, *arguments, sender=NAME):
        """The service sends a signal."""
        self.signal(sender, android_notify.OBJECT, android_notify.SERVICE, member, list(arguments))

    def calls(self, method):
        return [command for command in self.commands if command[0] == method]

    @staticmethod
    def notify(command):
        """The arguments of a Notify command by name; hints without their types."""
        names = ("app", "replaces", "icon", "summary", "body", "actions", "hints", "expire")
        sent = dict(zip(names, command[1:], strict=True))
        return dict(sent, hints={name: value for name, (_, value) in sent["hints"].items()})


class NotifierTests(unittest.TestCase):
    def make(self, **options):
        self.desktop, self.now, self.reports = Desktop(), [100.0], []
        return android_notify.Notifier("Fixture", "org.bifrost.fixture", connect=self.desktop.connect,
                                       clock=lambda: self.now[0], report=self.reports.append, threaded=False, entry=ENTRY,
                                       **options)

    def test_a_post_is_one_notify_call_with_the_apps_cleaned_text(self):
        notifier = self.make()
        notifier.post(KEY, "Daily\treward\n", "Open it & get <b>100</b>\nkeys\x00", 4, 0)
        self.assertIsNone(notifier.process())
        self.assertEqual(self.desktop.notify(self.desktop.commands[0]), dict(
            app="Fixture", replaces=0, icon="", summary="Daily reward",
            body="Open it &amp; get &lt;b&gt;100&lt;/b&gt;\nkeys", actions=["default", "Open"],
            hints={"urgency": 1, "resident": True, "desktop-entry": ENTRY}, expire=-1))

    def test_nothing_an_app_wrote_can_act_as_a_spoof(self):
        notifier = self.make()
        notifier.post(KEY, "-n evil ‮gnp.exe​\ud800", "-- \x1b[31mred\x07", 3, 0)
        notifier.process()
        sent = self.desktop.notify(self.desktop.commands[0])
        self.assertEqual((sent["summary"], sent["body"]), ("-n evil gnp.exe", "-- [31mred"))
        notifier.post(("org.bifrost.fixture", 8, None), "t" * 500, "b" * 5000, 3, 0)
        notifier.process()
        sent = self.desktop.notify(self.desktop.commands[-1])
        self.assertEqual((len(sent["summary"]), len(sent["body"])), (android_notify.TITLE_MAX, android_notify.BODY_MAX))
        self.assertTrue(sent["summary"].endswith("…") and sent["body"].endswith("…"))

    def test_an_empty_title_shows_the_apps_name_and_an_empty_post_shows_nothing(self):
        notifier = self.make()
        notifier.post(KEY, "", "Only a body", 3, 0)
        notifier.post(("org.bifrost.fixture", 8, None), " \n\x00", "", 3, 0)
        notifier.process()
        self.assertEqual(len(self.desktop.commands), 1)
        self.assertEqual(self.desktop.notify(self.desktop.commands[0])["summary"], "Fixture")

    def test_importance_sets_the_urgency_and_a_timeout_the_expiry(self):
        notifier = self.make()
        for number, (importance, timeout) in enumerate(((1, 0), (2, 5000), (3, 0), (5, 10 ** 9))):
            notifier.post(("org.bifrost.fixture", number, None), "t", "b", importance, timeout)
        notifier.process()
        sent = [self.desktop.notify(command) for command in self.desktop.commands]
        self.assertEqual([item["hints"]["urgency"] for item in sent], [0, 0, 1, 1])   # never critical
        self.assertEqual([item["expire"] for item in sent], [-1, 5000, -1, android_notify.MAX_EXPIRE_MS])

    def test_an_update_replaces_the_notification_after_a_second_and_the_same_text_again_does_nothing(self):
        notifier = self.make()
        notifier.post(KEY, "Downloading", "10%", 3, 0)
        notifier.process()
        first = self.desktop.next_id - 1
        for percent in ("20%", "30%", "40%"):    # a burst: only the latest is kept
            notifier.post(KEY, "Downloading", percent, 3, 0)
        wait = notifier.process()
        self.assertEqual(len(self.desktop.calls("Notify")), 1)
        self.assertAlmostEqual(wait, android_notify.MIN_INTERVAL)
        self.now[0] += android_notify.MIN_INTERVAL
        self.assertIsNone(notifier.process())
        sent = self.desktop.notify(self.desktop.calls("Notify")[1])
        self.assertEqual((sent["body"], sent["replaces"]), ("40%", first))
        self.now[0] += 5
        notifier.post(KEY, "Downloading", "40%", 3, 0)
        notifier.process()
        self.assertEqual(len(self.desktop.calls("Notify")), 2)

    def test_cancel_closes_the_notification_and_cancel_all_closes_every_one_of_the_app(self):
        notifier = self.make()
        for number in (1, 2, 3):
            notifier.post(("org.bifrost.fixture", number, None), "t", "b", 3, 0)
        notifier.process()
        notifier.cancel(("org.bifrost.fixture", 2, None))
        notifier.process()
        self.assertEqual([command[-1] for command in self.desktop.calls("CloseNotification")], [41])
        notifier.cancel_all("org.bifrost.fixture")
        notifier.process()
        self.assertEqual(sorted(command[-1] for command in self.desktop.calls("CloseNotification")), [40, 41, 42])
        # A held update is dropped too.
        notifier.post(KEY, "a", "b", 3, 0)
        notifier.process()
        notifier.post(KEY, "a", "c", 3, 0)
        notifier.process()
        notifier.cancel(KEY)
        self.now[0] += 5
        notifier.process()
        self.assertEqual(len(self.desktop.calls("Notify")), 4)

    def test_the_setting_is_checked_each_time_something_is_shown(self):
        allowed = [True]
        notifier = self.make(allowed=lambda: allowed[0])
        notifier.post(KEY, "a", "b", 3, 0)
        notifier.process()
        allowed[0] = False
        notifier.post(("org.bifrost.fixture", 8, None), "a", "b", 3, 0)
        notifier.process()
        self.assertEqual(len(self.desktop.calls("Notify")), 1)
        notifier = self.make(allowed=lambda: 1 / 0)     # a setting that cannot be read is a no
        notifier.post(KEY, "a", "b", 3, 0)
        notifier.process()
        self.assertEqual(self.desktop.commands, [])

    def test_at_most_ten_are_shown_and_thirty_sent_a_minute(self):
        notifier = self.make()
        for number in range(11):
            notifier.post(("org.bifrost.fixture", number, None), "t", "b", 3, 0)
            notifier.process()
            self.now[0] += 0.1
        self.assertEqual(len(notifier.shown), android_notify.MAX_SHOWN)
        self.assertEqual([command[-1] for command in self.desktop.calls("CloseNotification")], [40])   # the oldest went
        for number in range(11, 50):
            notifier.post(("org.bifrost.fixture", number, None), "t", "b", 3, 0)
            notifier.process()
        self.assertEqual(len(self.desktop.calls("Notify")), android_notify.MAX_PER_MINUTE)
        self.now[0] += 61
        notifier.post(("org.bifrost.fixture", 99, None), "t", "b", 3, 0)
        notifier.process()
        self.assertEqual(len(self.desktop.calls("Notify")), android_notify.MAX_PER_MINUTE + 1)

    def test_a_missing_service_is_reported_once_and_turns_the_notifier_off_after_three_failures(self):
        notifier = self.make()
        self.desktop.failure = "Failed to connect to bus"
        for number in range(5):
            notifier.post(("org.bifrost.fixture", number, None), "t", "b", 3, 0)
            notifier.process()
        self.assertEqual(self.desktop.attempts, android_notify.FAILURES_BEFORE_OFF)
        self.assertEqual(self.reports, ["ASGARD_NOTIFY_UNAVAILABLE Failed to connect to bus", "ASGARD_NOTIFY_OFF"])
        self.assertEqual(len(notifier.inbox), 0)      # and it takes no more

    def test_a_refused_call_keeps_the_connection_and_a_lost_one_connects_again(self):
        notifier = self.make()
        self.desktop.failure = "org.freedesktop.Notifications was not provided"
        notifier.post(KEY, "t", "b", 3, 0)
        notifier.process()                                      # no connection
        self.desktop.failure = None
        notifier.post(KEY, "t", "b", 3, 0)
        notifier.process()
        self.assertEqual((self.desktop.attempts, notifier.failures, len(notifier.shown)), (2, 0, 1))
        self.desktop.failure = "Created too many similar notifications in quick succession"
        notifier.post(("org.bifrost.fixture", 8, None), "t", "b", 3, 0)
        notifier.process()
        self.assertEqual((self.desktop.closed, notifier.failures), (0, 1))   # GNOME would drop the ones that show
        self.desktop.ended = True
        notifier.post(("org.bifrost.fixture", 9, None), "t", "b", 3, 0)
        notifier.process()
        self.desktop.failure, self.desktop.ended = None, False
        notifier.post(("org.bifrost.fixture", 9, None), "t", "b", 3, 0)
        notifier.process()
        self.assertEqual((self.desktop.closed, self.desktop.attempts, notifier.failures, notifier.off), (1, 3, 0, False))
        self.assertEqual(len(self.reports), 1)

    def test_a_click_a_button_and_a_dismissal_reach_the_app_and_running_out_does_not(self):
        notifier = self.make()
        long = "Mark as read " * 9
        notifier.post(KEY, "Message", "Hi", 3, 0, ["Reply later\x07", long, "Mute", "a fourth"])
        notifier.process()
        actions = self.desktop.notify(self.desktop.commands[0])["actions"]
        self.assertEqual(actions, ["default", "Open", "0", "Reply later", "1", long[:39] + "…", "2", "Mute"])
        place = dict(package="org.bifrost.fixture", id=7, tag=None)
        self.desktop.user("ActionInvoked", 40, "1")
        self.desktop.user("ActivationToken", 40, "token-1")
        self.desktop.user("ActionInvoked", 40, "default")
        self.desktop.user("ActionInvoked", 40, "default")       # a token is good for one click
        notifier.process()
        self.assertEqual(notifier.answers(), [dict(place, action="button", index=1, label=long),
                                              dict(place, action="open", activation="token-1"), dict(place, action="open")])
        self.assertEqual(notifier.answers(), [])
        self.desktop.user("NotificationClosed", 40, 2)
        self.desktop.user("NotificationClosed", 40, 2)
        notifier.process()
        self.assertEqual(notifier.answers(), [dict(place, action="dismiss")])
        for reason in (1, 3, 4):
            self.now[0] += 5
            notifier.post(KEY, "Message", f"after {reason}", 3, 0)
            notifier.process()
            self.assertEqual(self.desktop.notify(self.desktop.calls("Notify")[-1])["replaces"], 0)   # the old id is gone
            self.desktop.user("NotificationClosed", self.desktop.next_id - 1, reason)
            notifier.process()
        self.assertEqual((notifier.answers(), notifier.shown), ([], {}))

    def test_other_programs_ids_and_actions_are_not_taken_for_the_users(self):
        notifier = self.make()
        notifier.post(KEY, "Message", "Hi", 3, 0, ["Mute"])
        notifier.process()
        self.desktop.user("ActionInvoked", 40, "default", sender=":1.666")
        self.desktop.user("NotificationClosed", 40, 2, sender=":1.666")
        for arguments in ((39, "default"), (40, "1"), (40, "-1"), (40, "²"), (40, 5), (40,), ()):
            self.desktop.user("ActionInvoked", *arguments)
        self.desktop.user("ActivationToken", 40, "t" * 513)
        self.desktop.user("SomethingElse", 40, 2)
        notifier.process()
        self.assertEqual((notifier.answers(), len(notifier.shown), notifier.tokens), ([], 1, {}))
        for _ in range(40):
            self.desktop.user("ActionInvoked", 40, "0")
        notifier.process()
        taken = []
        while answers := notifier.answers():
            # The app ends when a reply is over 8192 bytes: the longest names Android and the supervisor let through.
            longest = [dict(answer, package="p" * 255, tag="\u20ac" * 128, label="\u20ac" * 40, activation="t" * 512) for answer in answers]
            self.assertLess(len(json.dumps(dict(notifications=longest, visible=False))), 8192)
            taken += answers
        self.assertEqual(len(taken), android_notify.MAX_ANSWERS)

    def test_a_desktop_without_actions_is_sent_none(self):
        notifier = self.make()
        self.desktop.capabilities = ["body"]
        notifier.post(KEY, "Message", "Hi", 3, 0, ["Mute"])
        notifier.process()
        self.assertEqual(self.desktop.notify(self.desktop.commands[0])["actions"], [])

    def test_closing_takes_what_is_shown_off_the_desktop(self):
        notifier = self.make()
        notifier.post(KEY, "t", "b", 3, 0)
        notifier.process()
        notifier.close()
        self.assertEqual([command[-1] for command in self.desktop.calls("CloseNotification")], [40])
        notifier.post(("org.bifrost.fixture", 8, None), "t", "b", 3, 0)   # after close nothing is taken
        self.assertEqual(len(notifier.inbox), 0)

    def test_closing_gives_up_after_the_first_close_the_desktop_does_not_answer(self):
        notifier = self.make()
        for number in range(4):
            notifier.post(("org.bifrost.fixture", number, None), "t", "b", 3, 0)
        notifier.process()
        self.desktop.failure = "The name org.freedesktop.Notifications was not provided by any .service files"
        notifier.close()
        self.assertEqual(len(self.desktop.calls("CloseNotification")), 1)

    def test_the_notifiers_own_thread_shows_a_post_and_closing_ends_it(self):
        shown = threading.Event()
        class Watched(Desktop):
            def call(self, *arguments):
                result = super().call(*arguments)
                if arguments[3] == "Notify": shown.set()
                return result
        notifier = android_notify.Notifier("Fixture", "org.bifrost.fixture", connect=Watched().connect,
                                           report=lambda line: None, entry=ENTRY)
        notifier.post(KEY, "t", "b", 3, 0)
        self.assertTrue(shown.wait(5), "the thread never sent the notification")
        notifier.close()
        self.assertFalse(notifier.thread.is_alive())


class FakeNotifier:
    def __init__(self):
        self.posted, self.cancelled, self.cancelled_all, self.closed = [], [], [], False
        self.answered = []

    def post(self, key, title, text, importance, timeout, actions):
        self.posted.append((key, title, text, importance, timeout, actions))

    def answers(self):
        answered, self.answered = self.answered, []
        return answered

    def cancel(self, key):
        self.cancelled.append(key)

    def cancel_all(self, package):
        self.cancelled_all.append(package)

    def close(self):
        self.closed = True


class ProcessHostOperationTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="asgard-notify-")
        self.addCleanup(self.temporary.cleanup)
        root = Path(self.temporary.name)
        stub = root / "emulator"
        stub.write_text("#!/bin/sh\nexec sleep 30\n")
        stub.chmod(0o755)
        self.notifier = FakeNotifier()
        self.host = android_processes.ProcessHost(
            root / "rootfs", stub, ["--android-binder-broker", str(root / "binder")], dict(os.environ),
            "/data/local/tmp/x.dex", root / "logs", notifier=self.notifier)
        self.addCleanup(lambda: None if self.host.stopped.is_set() else self.host.close())

    def ask(self, token=None, **fields):
        data = json.dumps(dict(fields, token=self.host.token if token is None else token)).encode()
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
            client.settimeout(5)
            client.connect(str(self.host.path))
            client.sendall(struct.pack("!I", len(data)) + data)
            length = struct.unpack("!I", android_processes.ProcessHost.receive(client, 4))[0]
            return json.loads(android_processes.ProcessHost.receive(client, length))

    def test_a_valid_notification_is_queued_and_the_reply_does_not_wait_for_the_desktop(self):
        self.assertEqual(self.ask(operation="notify", package="org.bifrost.fixture", id=-5, tag="t", title="Hi", text="there",
                                  importance=4, timeout=3000, actions=["Mute"]), {})
        self.assertEqual(self.ask(operation="notify", package="org.bifrost.fixture", id=1), {})   # title and text default
        self.assertEqual(self.notifier.posted, [(("org.bifrost.fixture", -5, "t"), "Hi", "there", 4, 3000, ["Mute"]),
                                                (("org.bifrost.fixture", 1, None), "", "", 3, 0, [])])

    def test_a_malformed_notification_is_refused_before_it_reaches_the_notifier(self):
        good = dict(operation="notify", package="org.bifrost.fixture", id=1, title="t", text="b")
        for change in (dict(package="a b"), dict(package=""), dict(package="x" * 256), dict(package=5), dict(id=True),
                       dict(id="1"), dict(id=2 ** 31), dict(id=-2 ** 31 - 1), dict(tag=5), dict(tag="t" * 129),
                       dict(title=5), dict(text=["b"]), dict(importance=9), dict(importance=True), dict(timeout=-1),
                       dict(timeout="1"), dict(actions="Mute"), dict(actions=[5]), dict(actions=["a"] * 4), dict(actions=["a" * 41])):
            self.assertIn("error", self.ask(**dict(good, **change)), change)
        self.assertEqual(self.notifier.posted, [])

    def test_the_app_fetches_what_the_user_did_with_its_task_poll(self):
        self.assertEqual(self.ask(operation="poll_task"), {})
        self.notifier.answered = [dict(package="org.bifrost.fixture", id=1, tag=None, action="open")]
        self.assertEqual(self.ask(operation="poll_task"), {"notifications": [
            dict(package="org.bifrost.fixture", id=1, tag=None, action="open")]})
        self.assertEqual(self.ask(operation="poll_task"), {})

    def test_cancel_takes_one_notification_or_all_of_a_package(self):
        self.assertEqual(self.ask(operation="notify_cancel", package="org.bifrost.fixture", id=3, tag="x"), {})
        self.assertEqual(self.ask(operation="notify_cancel", package="org.bifrost.fixture", all=True), {})
        self.assertEqual((self.notifier.cancelled, self.notifier.cancelled_all),
                         ([("org.bifrost.fixture", 3, "x")], ["org.bifrost.fixture"]))
        for fields in (dict(package="a b", all=True), dict(package="org.bifrost.fixture"), dict(all=True)):
            self.assertIn("error", self.ask(operation="notify_cancel", **fields), fields)

    def test_a_wrong_token_is_refused_and_a_host_without_a_notifier_answers_an_error(self):
        self.assertIn("error", self.ask(token="0" * 64, operation="notify", package="org.bifrost.fixture", id=1))
        self.assertEqual(self.notifier.posted, [])
        self.host.notifier = None
        self.assertIn("error", self.ask(operation="notify", package="org.bifrost.fixture", id=1))
        self.assertIn("error", self.ask(operation="notify_cancel", package="org.bifrost.fixture", all=True))

    def test_closing_the_host_closes_the_notifier(self):
        self.host.close()
        self.assertTrue(self.notifier.closed)


class FakeDesktop(desktop_bus.Bus):
    """A notification service on a bus of its own. `notified(service, id, fields)` runs for each Notify, on a thread of its own."""

    def __init__(self, environment, notified=None):
        self.notified, self.shown, self.closed, self.next_id = notified, [], [], 1
        super().__init__(environment=environment)
        self.call(desktop_bus.DBUS, "/org/freedesktop/DBus", desktop_bus.DBUS, "RequestName", "su", (android_notify.SERVICE, 0))

    def read(self):
        try:
            while True:
                kind, serial, fields, arguments = desktop_bus.unpack(self.receive)
                if kind == desktop_bus.METHOD_CALL:
                    self.answer(serial, fields, arguments)
                elif kind != desktop_bus.SIGNAL:
                    with self.changed:
                        self.replies[fields[desktop_bus.REPLY_SERIAL]] = kind, fields, arguments
                        self.changed.notify_all()
        except (OSError, EOFError, ValueError):
            pass

    def answer(self, serial, fields, arguments):
        member, sender = fields.get(desktop_bus.MEMBER), fields[desktop_bus.SENDER]
        reply = {desktop_bus.REPLY_SERIAL: serial, desktop_bus.DESTINATION: sender}
        if member == "GetCapabilities":
            self.send(desktop_bus.METHOD_RETURN, reply, "as", (["body", "actions"],))
        elif member == "Notify":
            number = arguments[1]
            if not number: number, self.next_id = self.next_id, self.next_id + 1
            self.sender = sender
            self.shown.append((number, arguments))
            self.send(desktop_bus.METHOD_RETURN, reply, "u", (number,))
            if self.notified: threading.Thread(target=self.notified, args=(self, number, arguments), daemon=True).start()
        elif member == "CloseNotification":
            self.closed.append(arguments[0])
            self.send(desktop_bus.METHOD_RETURN, reply)

    def user(self, member, signature, *arguments, broadcast=False):
        """Send a signal as GNOME does, to the sender of the notification alone, or as KDE does, to everyone."""
        fields = {desktop_bus.PATH: android_notify.OBJECT, desktop_bus.INTERFACE: android_notify.SERVICE, desktop_bus.MEMBER: member}
        if not broadcast: fields[desktop_bus.DESTINATION] = self.sender
        self.send(desktop_bus.SIGNAL, fields, signature, arguments)


def private_bus(test):
    """A session bus of the test's own, with no service that could start by itself; its environment."""
    directory = tempfile.TemporaryDirectory(prefix="asgard-bus-")
    test.addCleanup(directory.cleanup)
    config = Path(directory.name) / "bus.conf"
    config.write_text(f"""<busconfig><type>session</type><listen>unix:dir={directory.name}</listen><policy context="default">
        <allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy></busconfig>""")
    bus = subprocess.Popen(["dbus-daemon", f"--config-file={config}", "--nofork", "--print-address=1"], stdout=subprocess.PIPE, text=True)
    test.addCleanup(bus.stdout.close)
    test.addCleanup(bus.wait)
    test.addCleanup(bus.terminate)
    return dict(os.environ, DBUS_SESSION_BUS_ADDRESS=bus.stdout.readline().strip())


@unittest.skipUnless(shutil.which("busctl") and shutil.which("dbus-daemon"), "needs busctl and dbus-daemon")
class PrivateBusTests(unittest.TestCase):
    def wait(self, ready, message):
        deadline = time.monotonic() + 10
        while not ready() and time.monotonic() < deadline: time.sleep(0.02)
        self.assertTrue(ready(), message)

    def test_a_real_bus_carries_the_call_and_the_answers(self):
        environment = private_bus(self)
        monitor = subprocess.Popen(["busctl", "--address=" + environment["DBUS_SESSION_BUS_ADDRESS"], "monitor", "--json=short"],
                                   stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.addCleanup(monitor.stdout.close)
        self.addCleanup(monitor.wait)
        self.addCleanup(monitor.terminate)
        lines = []
        threading.Thread(target=lambda: lines.extend(iter(monitor.stdout.readline, "")), daemon=True).start()
        probe = desktop_bus.Bus(environment=environment)
        self.addCleanup(probe.close)
        def attached():
            probe.call(desktop_bus.DBUS, "/org/freedesktop/DBus", desktop_bus.DBUS, "GetId")
            return any("GetId" in line for line in lines)
        self.wait(attached, "the monitor never attached")
        desktop = FakeDesktop(environment)
        self.addCleanup(desktop.close)
        reports, answers = [], []
        notifier = android_notify.Notifier("Subway <Surfers>", "com.kiloo.subwaysurf", entry="asgard-com.kiloo.subwaysurf",
                                           report=reports.append, environment=environment)
        key = ("com.kiloo.subwaysurf", 7, None)
        notifier.post(key, "-Daily \u202e<b>reward</b>", "Open it & get 100 “keys”\nline2\x00", 4, 5000, ["Später"])
        self.wait(lambda: notifier.shown, "nothing was shown")
        self.wait(lambda: any('"member":"Notify"' in line for line in lines), "busctl saw no call")
        call = next(json.loads(line) for line in lines if '"member":"Notify"' in line)
        self.assertEqual(call["payload"], {"type": "susssasa{sv}i", "data": [
            "Subway <Surfers>", 0, "", "-Daily <b>reward</b>", "Open it &amp; get 100 “keys”\nline2",
            ["default", "Open", "0", "Später"],
            {"urgency": {"type": "y", "data": 1}, "resident": {"type": "b", "data": True},
             "desktop-entry": {"type": "s", "data": "asgard-com.kiloo.subwaysurf"}}, 5000]})
        def answered(count):
            answers.extend(notifier.answers())
            return len(answers) >= count
        number = desktop.shown[0][0]
        desktop.user("ActivationToken", "us", number, "abc")
        desktop.user("ActionInvoked", "us", number, "default")
        desktop.user("ActionInvoked", "us", number, "0", broadcast=True)
        desktop.user("NotificationClosed", "uu", number, 2, broadcast=True)
        self.wait(lambda: answered(3), "the answers never arrived")
        place = dict(package="com.kiloo.subwaysurf", id=7, tag=None)
        self.assertEqual(answers, [dict(place, action="open", activation="abc"), dict(place, action="button", index=0, label="Später"),
                                   dict(place, action="dismiss")])
        notifier.post(key, "Again", "", 3, 0)
        self.wait(lambda: len(desktop.shown) == 2 and notifier.shown, "the second notification never showed")
        notifier.close()
        self.assertEqual((desktop.closed, reports), ([desktop.shown[1][0]], []))

    def test_a_bus_without_the_service_and_no_bus_are_errors(self):
        bus = desktop_bus.Bus(environment=private_bus(self))
        self.addCleanup(bus.close)
        with self.assertRaises(OSError):
            bus.call(android_notify.SERVICE, android_notify.OBJECT, android_notify.SERVICE, "GetCapabilities")
        self.assertFalse(bus.ended)
        with self.assertRaisesRegex(OSError, "no session bus"):
            desktop_bus.Bus(environment={"DBUS_SESSION_BUS_ADDRESS": "unix:path=/nonexistent/bus"})


if __name__ == "__main__":
    unittest.main()
