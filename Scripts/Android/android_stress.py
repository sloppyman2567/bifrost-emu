#!/usr/bin/env python3
"""Random but repeatable steps with an app's screens and windows, its files, or sound and video (Tests/Stress/Android), checked against Android's rules.

The app opens and closes screens, dialogs and popups, turns and hides its window, taps, goes Back, sends results between its
screens and uses a service, often several at once. After each step it has to show what its model of Android says. A run that
breaks a rule is cut down to the steps it needs.

With --files it saves instead: files, folders and links in four of the app's folders, files that stay open while they are renamed or
deleted, a database, and downloads, which also have to arrive on the PC (in a folder of this test, never in ~/Bifrost).

With --media it plays and records: tracks, short effects, a player, and sound and videos that it encodes, puts in files, and decodes
again picture by picture. It uses no sound card and no microphone.

  android_stress.py                         a few sequences, as the test suite runs them
  android_stress.py --seed 1000 --seeds 200 other ones, to look for new bugs
  android_stress.py --seed 1234 --seeds 1 --no-shrink   one, with every step
  android_stress.py --files --steps 300     what the app saves, in longer sequences
  android_stress.py --media                 sound and video

The app runs off screen unless --show is given.
"""
import argparse
import contextlib
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_package as package
import android_paths
import android_processes

ROOT = package.ROOT
TOOLS = ROOT / "Tools/android-tools"
SOURCES = ROOT / "Tests/Stress/Android"
NAME = "org.bifrost.stress"
TURNS = "orientation|screenSize|smallestScreenSize|screenLayout"
MANIFEST = f"""<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="{NAME}" android:versionCode="1">
<uses-sdk android:minSdkVersion="26" android:targetSdkVersion="35"/>
<application android:label="Bifrost stress test" android:theme="@android:style/Theme.DeviceDefault.NoActionBar">
<activity android:name=".Screen$Home" android:exported="true"><intent-filter><action android:name="android.intent.action.MAIN"/>
<category android:name="android.intent.category.LAUNCHER"/></intent-filter></activity>
<activity android:name=".Screen$Opaque"/>
<activity android:name=".Screen$Handles" android:configChanges="{TURNS}" android:hardwareAccelerated="false"/>
<activity android:name=".Screen$Clear" android:theme="@android:style/Theme.Translucent.NoTitleBar"/>
<activity android:name=".Screen$Floating" android:theme="@android:style/Theme.DeviceDefault.Dialog.NoActionBar"/>
<service android:name=".Worker"/></application></manifest>"""


def command(*arguments):
    done = subprocess.run([str(each) for each in arguments], capture_output=True, text=True)
    if done.returncode:
        raise SystemExit(f"{arguments[0]} failed:\n{done.stdout[-3000:]}{done.stderr[-3000:]}")


def build(work):
    """The signed test app."""
    manifest, apk, classes, dex, key = (work / name for name in ("AndroidManifest.xml", "stress.apk", "classes", "dex", "key.p12"))
    manifest.write_text(MANIFEST)
    classes.mkdir()
    dex.mkdir()
    command(TOOLS / "aapt2", "link", "-I", TOOLS / "android.jar", "--manifest", manifest, "-o", apk)
    command(android_paths.javac() or "javac", "--release", "8", "-cp", TOOLS / "android.jar", "-d", classes, *sorted(SOURCES.glob("*.java")))
    command(android_paths.java(), "-cp", TOOLS / "d8.jar", "com.android.tools.r8.D8", "--min-api", "26", "--lib", TOOLS / "android.jar",
            "--output", dex, *classes.rglob("*.class"))
    with zipfile.ZipFile(apk, "a") as archive:
        archive.write(dex / "classes.dex", "classes.dex")
    command("keytool", "-genkeypair", "-keystore", key, "-storepass", "bifrost-test", "-keypass", "bifrost-test", "-alias", "stress",
            "-keyalg", "RSA", "-keysize", "2048", "-validity", "2", "-dname", "CN=Bifrost stress test")
    command(android_paths.java(), "-jar", TOOLS / "apksigner.jar", "sign", "--ks", key, "--ks-pass", "pass:bifrost-test", "--key-pass",
            "pass:bifrost-test", "--ks-key-alias", "stress", apk)
    return apk


class App:
    """The installed test app. Each launch runs a plan of several sequences."""

    def __init__(self, work, emulator, verbose, what=""):
        self.state, self.emulator, self.verbose, self.what = work / "state", emulator, verbose, what
        self.shared = work / "Bifrost"
        android_processes.shared_folder = lambda home=None: self.shared
        with self.quiet():
            package.install(build(work), self.state, ROOT / "Tools/android-runtime/rootfs", ROOT / "build/android-adapters",
                            TOOLS / "aapt2", TOOLS / "apksigner.jar", ROOT / "build/android-media")
        self.files = self.state / NAME / "rootfs/data/user/0" / NAME / "files"
        self.files.mkdir(parents=True, exist_ok=True)

    def quiet(self):
        return contextlib.nullcontext() if self.verbose else contextlib.redirect_stdout(io.StringIO())

    def run(self, sequences, until_failure=False):
        """For each (seed, steps, skipped): None, or what went wrong. `until_failure`: no answers after the first of those."""
        answers = []
        while len(answers) < len(sequences):
            left = sequences[len(answers):]
            shutil.rmtree(self.shared, ignore_errors=True)
            (self.files / "plan").write_text((self.what + "\n" if self.what else "") + "until a failure\n" * until_failure + "\n".join(
                " ".join([str(seed), str(steps), ",".join(map(str, sorted(skipped)))]).strip() for seed, steps, skipped in left))
            with self.quiet():
                package.launch(NAME, self.state, self.emulator, timeout=60 + 20 * len(left))
            log = (self.state / NAME / "managed/last-run.log").read_text(errors="replace")
            said = [line.removeprefix("STRESS ") for line in log.splitlines() if line.startswith("STRESS ")]
            runs, current = [], None
            for line in said:
                if line.startswith("begin "):
                    current = []
                    runs.append(current)
                elif current is not None:
                    current.append(line)
            for number, lines in enumerate(runs[:len(left)]):
                failed = next((i for i, line in enumerate(lines) if line.startswith("FAILED")), None)
                if failed is not None:
                    answers.append("\n".join(line for line in lines[failed + 1:] if line not in ("done", "stuck")))
                elif any(line.startswith("end ") for line in lines):
                    answers.append(self.downloads(number, lines) if self.what == "files" else None)
                else:
                    answers.append("the app ended in the middle; the end of its log:\n" + log[-4000:])
            if not runs:
                raise SystemExit("the test app did not start; its log:\n" + log[-6000:])
            if until_failure and any(answers):
                break
        return answers

    def downloads(self, number, lines):
        """None when the PC has the downloads that the app's sequence says it finished, and no others of it."""
        android = {line.split(" ", 2)[2]: line.split(" ", 2)[1] for line in lines if line.startswith("saved ")}
        here = {}
        for file in self.shared.rglob(f"{number}-*"):
            data = file.read_bytes()
            here[file.name] = f"{len(data)}/{zlib.crc32(data):x}"
        return None if android == here else f"on the PC:\nAndroid: {sorted(android.items())}\nhere:    {sorted(here.items())}"


def shrink(app, seed, steps, report):
    """Leaves out the steps a failure does not need. One launch tries every part of the same size."""
    numbers = [int(line.split(" ")[0]) for line in report.splitlines() if re.match(r"\d+ \S", line)]
    if not numbers:
        return report
    steps, kept, parts = numbers[-1] + 1, numbers[:-1], 2
    while kept:
        size = max(1, len(kept) // parts)
        tries = [kept[:i] + kept[i + size:] for i in range(0, len(kept), size)]
        everything = set(range(steps - 1))
        answers = app.run([(seed, steps, everything - set(each)) for each in tries], until_failure=True)
        better = next(((each, answer) for each, answer in zip(tries, answers) if answer), None)
        if better:
            kept, report = better
            parts = max(parts - 1, 2)
        elif size == 1:
            break
        else:
            parts = min(parts * 2, len(kept))
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--emu", type=Path, default=Path(os.environ.get("BIFROST_EMU", ROOT / "bifrost-emu")))
    parser.add_argument("--seed", type=int, default=1, help="the first seed")
    parser.add_argument("--seeds", type=int, default=8, help="how many sequences")
    parser.add_argument("--steps", type=int, default=50)
    what = parser.add_mutually_exclusive_group()
    what.add_argument("--files", action="store_const", dest="what", const="files", default="", help="what the app saves instead of its screens")
    what.add_argument("--media", action="store_const", dest="what", const="media", help="sound and video instead of its screens")
    parser.add_argument("--show", action="store_true", help="in a window on the desktop instead of off screen")
    parser.add_argument("--no-shrink", action="store_true", help="show every step of a failure")
    parser.add_argument("--verbose", action="store_true", help="show the launcher's own lines")
    args = parser.parse_args()
    if not args.show:
        os.environ["SDL_VIDEODRIVER"] = "offscreen"
    os.environ["SDL_AUDIODRIVER"] = os.environ["SDL_AUDIO_DRIVER"] = "dummy"  # SDL2's name and SDL3's
    with tempfile.TemporaryDirectory(prefix="bifrost-android-stress-") as work:
        app = App(Path(work), args.emu.resolve(), args.verbose, args.what)
        seeds = range(args.seed, args.seed + args.seeds)
        failures = 0
        for seed, report in zip(seeds, app.run([(seed, args.steps, ()) for seed in seeds])):
            if not report:
                continue
            failures += 1
            if not args.no_shrink:
                report = shrink(app, seed, args.steps, report)
            print(f"seed {seed}:\n" + "\n".join("    " + line for line in report.splitlines()), flush=True)
    print(f"android_stress: {args.seeds} sequences, seeds {seeds[0]} to {seeds[-1]}: "
          + ("ALL PASS" if not failures else f"{failures} FAILED"))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
