"""Exercise the actual smoke CLI offline with fake cached bytes and a stub Asgard."""
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]
STUB = r'''
import json
from pathlib import Path
import sys

args = sys.argv[1:]
state = Path(args[args.index("--state-root") + 1])
if "install" in args and Path(args[-1]).parent.name == "app.install":
    print("private-install-message")
    sys.exit(1)
if "config" in args and args[-3] == "app.config":
    sys.exit(1)
if "run" not in args:
    sys.exit(0)
package = args[-1]
if package == "app.launch":
    print("private-launch-message")
    sys.exit(1)
session = args[args.index("--session-id") + 1]
directory = state / package / "managed/sessions" / session
directory.mkdir(parents=True)
(directory / "session.json").write_text(json.dumps({"state":"timed_out", "exit_code":124, "token":"private-token"}))
text = "APP_RESUMED\n"
if package != "app.blank":
    text += "[frame] eglSwapBuffers n=1 at=1 dt=0ms\n"
if package == "app.crash":
    text += "Fatal signal 11\n"
if package == "app.helper":
    (directory / "processes").mkdir()
    (directory / "processes/worker.log").write_text("APP_CRASH exceptionClassName=TestError\n")
(directory / "stdout.log").write_text(text)
sys.exit(124)
'''


class SmokeCli(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        for source in ("Scripts/Testing/android_app_smoke.py", "Tools/Android/download_progress.py"):
            target = self.root / source
            target.parent.mkdir(parents=True)
            shutil.copyfile(ROOT / source, target)
        stub = self.root / "Scripts/Android/asgard.py"
        stub.parent.mkdir()
        stub.write_text(STUB)
        self.corpus = self.root / "corpus.json"
        self.work = self.root / "work"
        apps = []
        for name in ("fetch", "install", "config", "launch", "crash", "helper", "blank", "ok"):
            package = "app." + name
            apk = self.work / "apks" / package / "fixture.apk"
            apk.parent.mkdir(parents=True)
            apk.write_bytes(b"wrong" if name == "fetch" else b"test")
            apps.append(dict(package=package, kind="fixture", version="1", file=apk.name,
                             sha256=hashlib.sha256(b"test").hexdigest()))
        self.corpus.write_text(json.dumps({"apps": apps}))

    def cli(self, status, *args):
        # No systemd-run, host binaries, package repositories or real Android tools.
        command = [sys.executable, str(self.root / "Scripts/Testing/android_app_smoke.py"),
                   "--corpus", str(self.corpus), "--work", str(self.work), *map(str, args)]
        result = subprocess.run(command, capture_output=True, text=True, timeout=30, cwd=self.root,
                                env=dict(os.environ, PATH=""))
        self.assertEqual(result.returncode, status, result.stdout + result.stderr)
        self.assertNotIn("Traceback", result.stderr)
        self.assertNotIn("private-", result.stdout + result.stderr)
        return result.stdout

    def run_dir(self):
        run, = (self.work / "results").iterdir()
        return run

    def test_mixed_run_and_rejudge(self):
        self.cli(1)
        run = self.run_dir()
        original = (run / "results.json").read_text()
        self.assertNotIn("private-", original)
        self.assertEqual([row["verdict"] for row in json.loads(original)],
                         ["fetch-failed", "install-failed", "run-failed", "missing-session",
                          "native-crash", "presents", "no-frames", "presents"])
        text = self.cli(1, "--judge", run)
        for verdict in ("fetch-failed", "install-failed", "run-failed", "missing-session", "native-crash",
                        "helper process failed", "no-frames", "app.ok"):
            self.assertIn(verdict, text)
        self.assertEqual((run / "results.json").read_text(), original)

    def test_exit_codes(self):
        for name, code in (("ok", 0), ("crash", 1), ("helper", 1), ("blank", 1), ("install", 1)):
            with self.subTest(name=name):
                self.cli(code, "--only", name)
            if (self.work / "results").exists():
                (self.work / "results").rename(self.root / ("results-" + name))
        self.cli(2, "--only", "[")

    def test_missing_helper_logs_do_not_hide_a_recorded_crash(self):
        self.cli(1, "--only", "helper")
        run = self.run_dir()
        (run / "app.helper/processes/worker.log").unlink()
        self.assertIn("helper process failed", self.cli(1, "--judge", run))

    def test_minimal_legacy_failure(self):
        saved = [dict(package="app.install", verdict="install-failed", unsupported=[])]
        (self.root / "results.json").write_text(json.dumps(saved))
        self.assertIn("install-failed", self.cli(1, "--judge", self.root))

    def test_missing_and_stale_results(self):
        self.cli(0, "--only", "ok")
        run = self.run_dir()
        shutil.copytree(run / "app.ok", run / "app.launch")
        self.assertNotIn("app.launch", self.cli(0, "--judge", run))
        self.cli(1, "--judge", run, "--only", "launch")
        (run / "app.ok/session.json").unlink()
        self.assertIn("missing-session", self.cli(1, "--judge", run))

    def test_interrupted_selection(self):
        self.cli(0, "--only", "ok")
        run = self.run_dir()
        saved = run / "results.json"
        saved.write_text(json.dumps(json.loads(saved.read_text()) + [dict(package="app.crash", verdict="not-run")]))
        self.assertIn("not-run", self.cli(1, "--judge", run))
        self.cli(0, "--judge", run, "--only", "ok")
        saved.unlink()  # Older runs with just per-app logs remain readable.
        self.cli(0, "--judge", run)

    def test_fetch_only(self):
        self.assertIn("app.ok", self.cli(1, "--fetch-only"))
        self.cli(0, "--fetch-only", "--only", "ok")
        self.assertFalse((self.work / "results").exists())
        self.assertFalse((self.work / "state").exists())


if __name__ == "__main__":
    unittest.main()
