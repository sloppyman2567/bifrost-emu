#!/usr/bin/env python3
"""Time played (asgard stats): what counts, what is kept when a session's record goes, and what the command prints."""
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import time
import unittest
from unittest.mock import patch
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_package
import android_playtime as playtime
import android_sessions

PACKAGE = "org.example.game"
NOON = time.mktime((2026, 12, 30, 12, 0, 0, 0, 0, -1))
HOUR = 3600


class PlaytimeTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(); self.addCleanup(temporary.cleanup)
        self.state = Path(temporary.name); self.app = self.install(PACKAGE, "Game")

    def install(self, package, label, **fields):
        app = self.state / package; (app / "managed/sessions").mkdir(parents=True)
        (app / "package.json").write_text(json.dumps(dict(package=package, label=label, version_code=1, packages=[],
                                                          launcher={"kind": "managed_activity"}, **fields)))
        return app

    def session(self, started, app=None, **fields):
        app, name = app or self.app, uuid.uuid4().hex
        (app / "managed/sessions" / name).mkdir()
        record = dict(dict(session_id=name, package=app.name, state="closed", started_at=started), **fields)
        (app / "managed/sessions" / name / "session.json").write_text(json.dumps(record))
        return app / "managed/sessions" / name

    def command(self, *arguments):
        with patch.object(sys, "argv", ["asgard", "--state-root", str(self.state), "stats", *arguments]), \
                contextlib.redirect_stdout(io.StringIO()) as out:
            self.assertEqual(android_package.main(), 0)
        return out.getvalue()

    def test_a_session_counts_only_the_time_in_front(self):
        clock = [1000.0]
        with patch.object(android_sessions.time, "monotonic", lambda: clock[0]), patch("sys.stdout", io.StringIO()):
            session = android_sessions.Session(self.app, PACKAGE, 10001)
            for seconds, change in ((5, dict(state="running")), (60, dict(background=True)), (500, dict(background=False)),
                                    (30, {}), (10, dict(state="stopping")), (3, dict(state="closed", ended_at=time.time()))):
                clock[0] += seconds; session.update(**change)
                if change.get("background") is False:
                    clock[0] += 7; self.assertEqual(session.snapshot()["played_seconds"], 67); clock[0] -= 7
        self.assertEqual(playtime.summary(self.app, dict(session.data, played_seconds=130, played_at=1))["seconds"], 130)
        self.assertEqual(json.loads((session.directory / "session.json").read_text())["played_seconds"], 100)
        self.assertEqual(playtime.summary(self.app)["seconds"], 100)

    def test_totals_outlive_the_records_and_count_each_session_once(self):
        old = self.session(NOON - 9 * 24 * HOUR, ended_at=NOON - 9 * 24 * HOUR + 2 * HOUR)     # from before the time in front was kept
        self.session(NOON, played_seconds=HOUR, ended_at=NOON + 5 * HOUR)
        self.session(NOON, state="running")                                                 # ended with the power, nothing known
        before = playtime.summary(self.app)
        self.assertEqual((before["seconds"], before["sessions"], before["longest"]), (3 * HOUR, 2, 2 * HOUR))
        playtime.collect(self.app, "Game"); playtime.collect(self.app, "Game")
        android_package.remove_tree(old); playtime.collect(self.app)
        after = playtime.summary(self.app)
        self.assertEqual({key: after[key] for key in ("seconds", "sessions", "days", "first", "last")},
                         {key: before[key] for key in ("seconds", "sessions", "days", "first", "last")})
        self.session(NOON, played_seconds=60); self.assertEqual(playtime.summary(self.app)["seconds"], 3 * HOUR + 60)
        self.assertEqual((playtime.recent(after, 1, NOON), playtime.recent(after, 7, NOON), playtime.recent(after, 30, NOON)),
                         (HOUR, HOUR, 3 * HOUR))

    def test_a_removed_app_keeps_its_time_and_a_damaged_file_stops_nothing(self):
        self.session(time.time() - HOUR, played_seconds=HOUR)
        android_package.uninstall(self.state, PACKAGE)
        self.assertIn("Game (not installed)", self.command()); self.assertIn("1 h 0 min", self.command(PACKAGE))
        playtime.ledger_path(self.app).write_text('{"seconds": "x"}')
        self.assertEqual(self.command(), "Nothing played yet.\n")

    def test_the_command_lists_the_most_played_first(self):
        self.session(time.time(), played_seconds=20 * 60)
        self.session(time.time(), self.install("org.example.uma", "ウマ娘"), played_seconds=2 * HOUR)
        self.session(time.time(), self.install("org.example.system", "Sign-in", system=True), played_seconds=HOUR)
        lines = self.command().splitlines()
        self.assertEqual(lines[0], "2 h 20 min played in 2 apps, since today")
        self.assertEqual(lines[3:], ["ウマ娘  2 h 0 min  1 session  last played today", "Game       20 min  1 session  last played today"])
        self.assertEqual([app["package"] for app in json.loads(self.command("--json"))], ["org.example.uma", PACKAGE])
        self.assertIn("Sessions:      1", self.command("game"))


if __name__ == "__main__":
    unittest.main()
