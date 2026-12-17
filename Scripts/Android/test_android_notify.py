#!/usr/bin/env python3
"""An Android app's notifications reach the desktop cleaned, limited and only while its setting says allow.

`FrameworkNotificationRelay` sends each notification an app posts to the supervisor (`ProcessHost` `notify` and
`notify_cancel`), and `android_notify.Notifier` shows it through org.freedesktop.Notifications with `busctl`. The app is
untrusted, so these tests drive the notifier with a stand-in for `busctl` (what it sends, when, and what it refuses), the
supervisor's two operations over their real socket, and one real `busctl` against a private bus daemon (the encoding of the
call; skipped without `busctl` and `dbus-daemon`). The guest side is checked by `test_android_framework.py` (`ManagedServiceBatch`: HOST_NOTIFICATIONS_RELAYED).
Nothing here talks to the desktop's own notification service.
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

KEY = ("org.bifrost.fixture", 7, None)
ENTRY = "asgard-org.bifrost.fixture"


class Desktop:
    """A stand-in for busctl: records each command and answers Notify with a new id."""

    def __init__(self):
        self.commands, self.next_id, self.failure = [], 40, None

    def __call__(self, command):
        self.commands.append(command)
        if isinstance(self.failure, Exception):
            raise self.failure
        if self.failure:
            return subprocess.CompletedProcess(command, 1, "", self.failure + "\n")
        reply = json.dumps({"type": "u", "data": [self.next_id]}) if command[9] == "Notify" else ""
        self.next_id += command[9] == "Notify"
        return subprocess.CompletedProcess(command, 0, reply, "")

    def calls(self, method):
        return [command for command in self.commands if command[9] == method]

    @staticmethod
    def notify(command):
        """The arguments of a Notify command by name; hints as a dict."""
        arguments = command[10:]
        count = int(arguments[7])
        hints = {arguments[8 + 3 * i]: arguments[10 + 3 * i] for i in range(count)}
        return dict(signature=arguments[0], app=arguments[1], replaces=arguments[2], icon=arguments[3], summary=arguments[4],
                    body=arguments[5], actions=arguments[6], hints=hints, expire=arguments[-1])


class NotifierTests(unittest.TestCase):
    def make(self, **options):
        self.desktop, self.now, self.reports = Desktop(), [100.0], []
        return android_notify.Notifier("Fixture", "org.bifrost.fixture", run=self.desktop, which=lambda name: "/usr/bin/" + name,
                                       clock=lambda: self.now[0], report=self.reports.append, threaded=False, entry=ENTRY,
                                       **options)

    def test_a_post_is_one_notify_call_with_the_apps_cleaned_text(self):
        notifier = self.make()
        notifier.post(KEY, "Daily\treward\n", "Open it & get <b>100</b>\nkeys\x00", 4, 0)
        self.assertIsNone(notifier.process())
        command = self.desktop.commands[0]
        self.assertEqual(command[:10], ["/usr/bin/busctl", "--user", "--json=short", "--timeout=3", "--", "call",
                                        android_notify.SERVICE, android_notify.OBJECT, android_notify.SERVICE, "Notify"])
        self.assertEqual(self.desktop.notify(command), dict(
            signature="susssasa{sv}i", app="Fixture", replaces="0", icon="", summary="Daily reward",
            body="Open it &amp; get &lt;b&gt;100&lt;/b&gt;\nkeys", actions="0",
            hints={"urgency": "1", "desktop-entry": ENTRY}, expire="-1"))

    def test_nothing_an_app_wrote_can_act_as_an_option_or_a_spoof(self):
        notifier = self.make()
        notifier.post(KEY, "-n evil ‮gnp.exe​\ud800", "-- \x1b[31mred\x07", 3, 0)
        notifier.process()
        command = self.desktop.commands[0]
        self.assertLess(command.index("--"), command.index("Notify"))        # after it, a leading dash is a value
        sent = self.desktop.notify(command)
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
        self.assertEqual([item["hints"]["urgency"] for item in sent], ["0", "0", "1", "1"])   # never critical
        self.assertEqual([item["expire"] for item in sent], ["-1", "5000", "-1", str(android_notify.MAX_EXPIRE_MS)])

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
        self.assertEqual((sent["body"], sent["replaces"]), ("40%", str(first)))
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
        self.assertEqual([command[-1] for command in self.desktop.calls("CloseNotification")], ["41"])
        self.assertEqual(self.desktop.calls("CloseNotification")[0][10], "u")
        notifier.cancel_all("org.bifrost.fixture")
        notifier.process()
        self.assertEqual(sorted(command[-1] for command in self.desktop.calls("CloseNotification")), ["40", "41", "42"])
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
        self.assertEqual([command[-1] for command in self.desktop.calls("CloseNotification")], ["40"])   # the oldest went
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
        self.assertEqual(len(self.desktop.commands), android_notify.FAILURES_BEFORE_OFF)
        self.assertEqual(self.reports, ["ASGARD_NOTIFY_UNAVAILABLE Failed to connect to bus", "ASGARD_NOTIFY_OFF"])
        self.assertEqual(len(notifier.inbox), 0)      # and it takes no more

    def test_no_busctl_and_a_slow_busctl_count_as_failures_and_a_success_resets_them(self):
        notifier = self.make()
        self.desktop.failure = FileNotFoundError("[Errno 2] No such file or directory: 'busctl'")
        notifier.post(KEY, "t", "b", 3, 0)
        notifier.process()
        self.desktop.failure = subprocess.TimeoutExpired("busctl", 5)
        notifier.post(("org.bifrost.fixture", 8, None), "t", "b", 3, 0)
        notifier.process()
        self.assertEqual(notifier.failures, 2)
        self.desktop.failure = None
        notifier.post(("org.bifrost.fixture", 9, None), "t", "b", 3, 0)
        notifier.process()
        self.assertEqual((notifier.failures, notifier.off), (0, False))
        self.assertEqual(len(self.reports), 1)

    def test_closing_takes_what_is_shown_off_the_desktop(self):
        notifier = self.make()
        notifier.post(KEY, "t", "b", 3, 0)
        notifier.process()
        notifier.close()
        self.assertEqual([command[-1] for command in self.desktop.calls("CloseNotification")], ["40"])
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
        desktop, shown = Desktop(), threading.Event()
        def run(command):
            result = desktop(command)
            shown.set()
            return result
        notifier = android_notify.Notifier("Fixture", "org.bifrost.fixture", run=run, report=lambda line: None, entry=ENTRY)
        notifier.post(KEY, "t", "b", 3, 0)
        self.assertTrue(shown.wait(5), "the thread never sent the notification")
        notifier.close()
        self.assertFalse(notifier.thread.is_alive())


class FakeNotifier:
    def __init__(self):
        self.posted, self.cancelled, self.cancelled_all, self.closed = [], [], [], False

    def post(self, key, title, text, importance, timeout):
        self.posted.append((key, title, text, importance, timeout))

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
                                  importance=4, timeout=3000), {})
        self.assertEqual(self.ask(operation="notify", package="org.bifrost.fixture", id=1), {})   # title and text default
        self.assertEqual(self.notifier.posted, [(("org.bifrost.fixture", -5, "t"), "Hi", "there", 4, 3000),
                                                (("org.bifrost.fixture", 1, None), "", "", 3, 0)])

    def test_a_malformed_notification_is_refused_before_it_reaches_the_notifier(self):
        good = dict(operation="notify", package="org.bifrost.fixture", id=1, title="t", text="b")
        for change in (dict(package="a b"), dict(package=""), dict(package="x" * 256), dict(package=5), dict(id=True),
                       dict(id="1"), dict(id=2 ** 31), dict(id=-2 ** 31 - 1), dict(tag=5), dict(tag="t" * 129),
                       dict(title=5), dict(text=["b"]), dict(importance=9), dict(importance=True), dict(timeout=-1),
                       dict(timeout="1")):
            self.assertIn("error", self.ask(**dict(good, **change)), change)
        self.assertEqual(self.notifier.posted, [])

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


@unittest.skipUnless(shutil.which("busctl") and shutil.which("dbus-daemon"), "needs busctl and dbus-daemon")
class BusctlEncodingTests(unittest.TestCase):
    """The notifier's real command against a private bus, read back with `busctl monitor`. There is no notification
    service on it, so the call itself fails; what matters is the call that went out."""

    def test_the_call_a_real_busctl_sends_carries_every_field_as_one_value(self):
        bus = subprocess.Popen(["dbus-daemon", "--session", "--nofork", "--print-address=1"], stdout=subprocess.PIPE,
                               stderr=subprocess.DEVNULL, text=True)
        self.addCleanup(bus.stdout.close)
        self.addCleanup(bus.wait)
        self.addCleanup(bus.terminate)
        address = bus.stdout.readline().strip()
        if not address:
            self.skipTest("a private session bus did not start")
        monitor = subprocess.Popen(["busctl", "--address=" + address, "monitor", "--json=short"], stdout=subprocess.PIPE,
                                   stderr=subprocess.DEVNULL, text=True)
        self.addCleanup(monitor.stdout.close)
        self.addCleanup(monitor.wait)
        self.addCleanup(monitor.terminate)
        lines = []
        threading.Thread(target=lambda: lines.extend(iter(monitor.stdout.readline, "")), daemon=True).start()
        deadline = time.monotonic() + 10
        while not any("GetId" in line for line in lines) and time.monotonic() < deadline:   # the monitor is attached
            subprocess.run(["busctl", "--address=" + address, "--timeout=2", "call", "org.freedesktop.DBus", "/org/freedesktop/DBus",
                            "org.freedesktop.DBus", "GetId"], capture_output=True)
            time.sleep(0.1)
        self.assertTrue(any("GetId" in line for line in lines), "the monitor never attached")
        reports = []
        notifier = android_notify.Notifier("Subway <Surfers>", "com.kiloo.subwaysurf", entry="asgard-com.kiloo.subwaysurf",
                                           threaded=False, report=reports.append,
                                           environment=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address))
        notifier.post(("com.kiloo.subwaysurf", 7, None), "-Daily ‮<b>reward</b>", "Open it & get 100 “keys”\nline2\x00", 4, 5000)
        notifier.process()
        deadline = time.monotonic() + 5
        while not any('"Notify"' in line for line in lines) and time.monotonic() < deadline:
            time.sleep(0.1)
        calls = [json.loads(line) for line in lines if '"member":"Notify"' in line]
        self.assertEqual(len(calls), 1, lines)
        self.assertEqual(calls[0]["payload"], {"type": "susssasa{sv}i", "data": [
            "Subway <Surfers>", 0, "", "-Daily <b>reward</b>", "Open it &amp; get 100 “keys”\nline2", [],
            {"urgency": {"type": "y", "data": 1}, "desktop-entry": {"type": "s", "data": "asgard-com.kiloo.subwaysurf"}},
            5000]})
        self.assertTrue(reports and reports[0].startswith("ASGARD_NOTIFY_UNAVAILABLE"), reports)


if __name__ == "__main__":
    unittest.main()
