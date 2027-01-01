#!/usr/bin/env python3
"""Recorded benchmarks: what counts as one, which ones a name means, and what a comparison may claim. The recorder itself is covered by
Tests/Unit/window_stats_benchmark.cpp."""
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_benchmark as benchmark
import android_settings

PACKAGE = "org.example.game"


def write(app, name, *, version="2.4.0", started="2026-12-24 07:00:00", fps=50.0, launch=None, **changes):
    """A recording as the emulator writes it."""
    folder = app / benchmark.FOLDER; folder.mkdir(parents=True, exist_ok=True)
    data = {"format": 2, "bifrost": version, "started": started, "app": "Game", "backend": "Android Vulkan", "cpu": "CPU", "gpu": "Card",
            "spoofed_gpu": "", "window": [1920, 1080], "seconds": 60.0, "frames": 3000, "fps": fps, "low_1": fps / 2, "low_01": fps / 3,
            "longest_ms": 80.0, "over_25": 12, "over_50": 2, "over_100": 0, "pauses": 0, "busiest_thread": "Main", "busiest_ms": 900 / fps,
            "process_ms": 40.0, "cpu_percent": 30.0, "gpu_percent": None, "ram": 1, "vram": None,
            "launch": json.dumps(launch or {}), "frame_ms": [20.0, 20.0], **changes}
    (folder / (name + ".json")).write_text(json.dumps(data))


class BenchmarkTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(); self.addCleanup(self.temporary.cleanup)
        self.app = Path(self.temporary.name) / PACKAGE

    def test_recordings_are_listed_in_order_and_other_files_are_left_out(self):
        self.assertEqual(benchmark.recordings(self.app), [])
        write(self.app, "b", started="2026-12-24 08:00:00"); write(self.app, "a", started="2026-12-24 09:00:00")
        write(self.app, "newer", format=3); write(self.app, "empty", frame_ms=[]); write(self.app, "odd", window=[1])
        (self.app / benchmark.FOLDER / "half.json").write_text('{"format": 1')
        write(self.app, "note", started="2026-12-24 10:00:00", launch=["not", "a", "launch"])
        found = benchmark.recordings(self.app)
        self.assertEqual([Path(r["file"]).stem for r in found], ["b", "a", "note"])
        self.assertEqual(found[2]["launch"], {})
        self.assertEqual(len(benchmark.listing(found)), 4)
        self.assertIn("Average: 50.0 FPS", "\n".join(benchmark.details(found[0])))

    def test_numbers_and_versions_name_recordings(self):
        for index, version in enumerate(("2.3.0", "2.3.0", "2.4.0", "2.4.0")): write(self.app, str(index), version=version, started=f"2026-12-24 0{index}:00:00")
        found = benchmark.recordings(self.app)
        for text, expected in (("3", [2]), ("1-3", [0, 1, 2]), ("4,1", [3, 0]), ("2,2", [1]), ("2.4.0", [2, 3])):
            self.assertEqual(benchmark.select(found, text), [found[i] for i in expected], text)
        for text in ("0", "5", "2-9", "last", "", "1-", "9.9.9"):
            with self.assertRaises(ValueError, msg=text): benchmark.select(found, text)
        self.assertEqual(benchmark.versions(found), ["2.3.0", "2.4.0"])

    def test_a_comparison_claims_only_what_the_runs_show(self):
        def runs(version, *rates, **changes): return [dict(self.recording(version, fps, **changes)) for fps in rates]
        old, new = runs("2.3.0", 50, 51, 49), runs("2.4.0", 55, 56, 54)
        rows = {row[0]: row for row in benchmark.compare(old, new)}
        self.assertEqual(rows["Average"][-1], "better"); self.assertAlmostEqual(rows["Average"][-2], 10)
        self.assertEqual(rows["CPU a frame, busiest thread"][-1], "better")                  # less is better there
        self.assertEqual(rows["Longest frame"][-1], "same")
        self.assertEqual({row[0]: row[-1] for row in benchmark.compare(new, old)}["Average"], "worse")
        self.assertEqual({row[0]: row[-1] for row in benchmark.compare(old, runs("2.4.0", 50.5, 58))}["Average"], "too close to tell")
        single = benchmark.comparison(old[:1], new[:1])
        self.assertIn("One run says little", single)
        for word in ("better", "worse"): self.assertNotIn(word, single)
        self.assertNotIn("Not the same", benchmark.comparison(old, new))
        other = benchmark.comparison(old, runs("2.4.0", 55, 56, window=[1280, 720], busiest_ms=None))
        self.assertIn("Not the same window size: 1920 x 1080 against 1280 x 720", other)
        self.assertNotIn("busiest thread, ms", other)                                       # not measured on one side
        self.assertIn("at their 60 FPS limit", benchmark.comparison(runs("2.3.0", 59.8, 60), runs("2.4.0", 59.9, 60)))
        self.assertIn("Average: 50.0 to 55.0 FPS (+10.0%, better)", benchmark.brief_comparison(old, new))

    def test_an_older_recording_names_the_same_graphics(self):
        for old, new in (("Android EGL (OpenGL ES)", "OpenGL ES"), ("Android Vulkan", "Vulkan"), ("Android Surface (Vulkan)", "Vulkan")):
            before, after = self.recording("2.5.0", 50, backend=old), self.recording("2.6.0", 50, backend=new)
            self.assertNotIn("raphics", "\n".join(benchmark.differences([before], [after])))
        self.assertIn("raphics", "\n".join(benchmark.differences([before], [self.recording("2.6.0", 50, backend="OpenGL ES")])))

    def test_the_lows_of_older_recordings_are_worked_out_again(self):
        frames = [10.0] * 990 + [40.0] * 9 + [110.0]
        old = self.recording("2.4.0", 50, format=1, low_1=21.3, low_01=9.1, frame_ms=frames)
        self.assertAlmostEqual(old["low_1"], 25); self.assertAlmostEqual(old["low_01"], 1000 / 110)
        self.assertEqual(self.recording("2.4.0", 50, low_1=30.0, frame_ms=frames)["low_1"], 30.0)
        self.assertAlmostEqual(self.recording("2.4.0", 50, format=1, frame_ms=[20.0, 25.0])["low_1"], 40)
        self.assertIsNone(self.recording("2.4.0", 50, format=1, frame_ms=["x", 1.0]))

    def test_a_recording_shows_what_was_in_use(self):
        one = self.recording("2.4.0", 50, cpu_percent=18.8, gpu_percent=47.7, ram=2984624128, vram=647430144)
        for text in (benchmark.details(one), benchmark.brief(one)):
            self.assertIn("In use on average: processor 19%, graphics card 48%", "\n".join(text))
            self.assertIn("Most memory held by Bifrost: 3.0 GB RAM, 0.6 GB VRAM", "\n".join(text))
        unknown = self.recording("2.4.0", 50, cpu_percent=None, gpu_percent=None, ram=0, vram=None)
        self.assertEqual(benchmark.usage(unknown), [])

    def test_a_recording_says_what_held_its_frames_up(self):
        parts = [{"thread": "Main", "what": "running", "normal_ms": 9.0, "slow_ms": 10.0},
                 {"thread": "Loader", "what": "translating code", "normal_ms": 0.0, "slow_ms": 21.5}]
        slowest = [{"at_ms": 61000.0, "ms": 48.2, "parts": [["Main", "running", 9.0], ["Loader", "translating code", 39.0]]}]
        one = self.recording("2.8.0", 50, held_up={"normal_frames": 2990, "slow_frames": 10, "events_lost": 0, "parts": parts, "slowest": slowest})
        text = "\n".join(benchmark.details(one))
        self.assertRegex(text, r"Loader: translating code +0\.00 +21\.50\n +Main: running +9\.00 +10\.00\n")     # the largest difference first
        self.assertIn("At 1:01, 48 ms: Loader translating code 39, Main running 9", text)
        self.assertIn("Slow frames took longer because of: Loader translating code (+21.5 ms), Main running (+1.0 ms)", benchmark.brief(one))
        smooth = self.recording("2.8.0", 50, held_up={"normal_frames": 3000, "slow_frames": 0, "parts": parts[:1], "slowest": []})
        self.assertEqual(benchmark.slow_because(smooth), [])
        for unusable in (None, {}, {"parts": [{}]}, "text"):
            self.assertEqual(benchmark.waits(self.recording("2.8.0", 50, held_up=unusable)), [])

    def test_a_profile_from_the_start_says_what_the_first_picture_waited_for(self):
        begun = {"ms": 7100.0, "parts": [["main", "running", 3000.0], ["main", "in read", 400.0], ["draw", "translating code", 900.0], ["main", "running", 500.0]],
                 "code": [["main", "libart.so", "function 0x10", 2100], ["draw", "Bifrost", "", 800]]}
        one = self.recording("2.8.2", 50, profile=True, held_up={"normal_frames": 9, "slow_frames": 0, "parts": [], "slowest": [], "start": begun})
        text = "\n".join(benchmark.details(one))
        self.assertRegex(text, r"first picture came after 7\.1 s.*\n +3500  main: running\n +900  draw: translating code\n +400  main: in read\n")
        self.assertRegex(text, r" 2100  main: libart\.so function 0x10\n +800  draw: Bifrost\n")
        for unusable in (None, {}, {"start": {}}, {"start": {"ms": 1, "parts": [["a"]], "code": []}}):
            self.assertEqual(benchmark.start({"held_up": unusable}), [])

    def test_a_profile_says_which_code_ran_and_stays_out_of_comparisons(self):
        rows = [{"thread": "Main", "where": "libunity.so", "function": "function 0x10", "guest": True, "samples": 60, "slow": 5},
                {"thread": "Main", "where": "Bifrost", "function": "translate", "guest": False, "samples": 40, "slow": 15}]
        held = {"normal_frames": 9, "slow_frames": 1, "parts": [], "slowest": [], "cpu": {"rate": 997, "samples": 100, "slow_samples": 20, "lost": 0, "code": rows}}
        write(self.app, "1", version="2.8.0"); write(self.app, "2", version="2.8.0", started="2026-12-24 08:00:00", profile=True, held_up=held)
        plain, profile = benchmark.recordings(self.app)
        text = "\n".join(benchmark.details(profile))
        self.assertRegex(text, r"libunity\.so +60\.0% +25\.0%"); self.assertRegex(text, r"Main: Bifrost translate +40\.0% +75\.0%")
        self.assertEqual(benchmark.select([plain, profile], "2.8.0"), [plain])
        self.assertIn("Not the same kind of recording: benchmark against profile", benchmark.differences([plain], [profile]))
        held["cpu"] = {"unavailable": "the kernel doesn't allow it"}
        self.assertEqual(benchmark.processor({"held_up": held}), ["Which code ran is not known: the kernel doesn't allow it"])

    def recording(self, version, fps, **changes):
        write(self.app, "one", version=version, fps=fps, **changes)
        return benchmark.load(self.app / benchmark.FOLDER / "one.json")

    def test_a_launch_names_the_folder_and_describes_itself(self):
        self.app.mkdir(); (self.app / "package.json").write_text('{"version_name": "1.2"}')
        android_settings.save(self.app, {"phone": "s24-ultra", "resolution": "1080", "back_key": "f2", "property.ro.serialno": "SECRET1"})
        _, env = android_settings.apply_to_launch(self.app, [], {})
        self.assertEqual(env["BIFROST_BENCHMARK_DIR"], str(self.app / benchmark.FOLDER))
        launch = json.loads(env["BIFROST_BENCHMARK_LAUNCH"])
        self.assertEqual((launch["package"], launch["version"], launch["settings"]), (PACKAGE, "1.2", {"resolution": "1080"}))
        self.assertIn("Galaxy S24 Ultra", launch["device"]["Spoofed as"]); self.assertNotIn("SECRET1", env["BIFROST_BENCHMARK_LAUNCH"])
        self.assertFalse([key for key in android_settings.auxiliary_environment(env) if "BENCHMARK" in key])     # a sign-in window's frames aren't the game's

    def test_the_command_lists_shows_and_compares(self):
        import android_package
        def run(*arguments):
            out = io.StringIO()
            with patch.object(sys, "argv", ["asgard", "--state-root", str(self.app.parent), "benchmark", *arguments]), \
                    contextlib.redirect_stdout(out), contextlib.redirect_stderr(out): code = android_package.main()
            return code, out.getvalue()
        self.app.mkdir()
        (self.app / "package.json").write_text(json.dumps({"schema_version": 1, "package": PACKAGE, "label": "Game", "version_name": "1.2",
                                                            "launcher": {"class": "a.B", "kind": "managed_activity"}}))
        self.assertIn("Press F9", run()[1])
        code, text = run(PACKAGE); self.assertEqual(code, 1); self.assertIn("No benchmark recorded", text)
        write(self.app, "1", version="2.3.0"); write(self.app, "2", fps=55.0, started="2026-12-24 08:00:00")
        self.assertIn("2 recorded", run()[1])
        self.assertIn("2.3.0", run(PACKAGE)[1]); self.assertIn("Average: 55.0 FPS", run(PACKAGE, "2")[1])
        self.assertIn("+10.0%", run(PACKAGE, "--compare", "2.3.0", "2")[1])
        self.assertEqual(len(json.loads(run(PACKAGE, "--json")[1])), 2)
        self.assertEqual(run(PACKAGE, "7")[0], 1)


if __name__ == "__main__":
    unittest.main()
