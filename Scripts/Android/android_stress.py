#!/usr/bin/env python3
"""Random but repeatable steps with an app's screens and windows, its files, sound and video, or its notifications (Tests/Stress/Android), checked against Android's rules.

The app opens and closes screens, dialogs and popups, turns and hides its window, taps, goes Back, sends results between its
screens and uses a service, often several at once. After each step it has to show what its model of Android says. A run that
breaks a rule is cut down to the steps it needs.

With --files it saves instead: files, folders and links in four of the app's folders, files that stay open while they are renamed or
deleted, a database, and downloads, which also have to arrive on the PC (in a folder of this test, never in ~/Bifrost).

With --media it plays and records: tracks, short effects, a player, and sound and videos that it encodes, puts in files, and decodes
again picture by picture. It uses no sound card and no microphone.

With --notes it posts and cancels notifications, with their channels and groups. They go to a desktop of this test, which also clicks and
dismisses them, never to the real one.

  android_stress.py                         a few sequences, as the test suite runs them
  android_stress.py --seed 1000 --seeds 200 other ones, to look for new bugs
  android_stress.py --seed 1234 --seeds 1 --no-shrink   one, with every step
  android_stress.py --files --steps 300     what the app saves, in longer sequences
  android_stress.py --media                 sound and video
  android_stress.py --notes                 notifications

The app runs off screen unless --show is given.
"""
import argparse
import contextlib
import html
import io
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import zipfile
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parent))
import android_notify
import android_package as package
import android_paths
import android_processes
import android_settings

ROOT = package.ROOT
TOOLS = ROOT / "Tools/android-tools"
SOURCES = ROOT / "Tests/Stress/Android"
NAME = "org.bifrost.stress"
TURNS = "orientation|screenSize|smallestScreenSize|screenLayout"
MANIFEST = f"""<manifest xmlns:android="http://schemas.android.com/apk/res/android" package="{NAME}" android:versionCode="1">
<uses-sdk android:minSdkVersion="26" android:targetSdkVersion="35"/>
<uses-permission android:name="android.permission.POST_NOTIFICATIONS"/>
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


class Desktop:
    """The desktop's notification service for --notes, in place of android_notify's connection to the real one. The app asks it with a
    file: what it shows, or to click, press or dismiss one."""
    ended = False

    def __init__(self, folder):
        self.folder, self.shown, self.number, self.lock = folder, {}, 0, threading.Lock()
        # The limits on a flood are android_notify's own, and test_android_notify.py checks them.
        android_notify.MIN_INTERVAL, android_notify.MAX_SHOWN, android_notify.MAX_PER_MINUTE = 0.02, 10 ** 6, 10 ** 6
        android_notify.Bus = self.connect
        notify = android_processes.ProcessHost.notify
        android_processes.ProcessHost.notify = lambda host, request: (time.sleep(0.005), notify(host, request))[1]  # a busy supervisor
        os.environ["DBUS_SESSION_BUS_ADDRESS"] = "unix:path=/nonexistent"  # whatever happens, nothing reaches the real one
        threading.Thread(target=self.serve, daemon=True).start()

    def connect(self, signal, environment, timeout):
        self.signal, self.shown = signal, {}
        return self

    def listen(self, *match): pass
    def close(self): pass

    def call(self, service, path, interface, method, signature="", arguments=()):
        with self.lock:
            if method == "GetCapabilities": return [["actions", "body", "body-markup"]], ":1.1"
            if method == "CloseNotification":
                self.shown.pop(arguments[0], None)
                return [], ":1.1"
            _, number, _, title, body, actions, _, _ = arguments
            if number not in self.shown:
                self.number += 1
                number = self.number
            self.shown[number] = (title, html.unescape(body).replace("\n", " "), actions[3::2])
            return [number], ":1.1"

    def answer(self, request):
        kind, _, rest = request.partition(" ")
        with self.lock:
            if kind == "state":
                return "\n".join("\t".join((title, body, ",".join(buttons))) for title, body, buttons in self.shown.values() if title.startswith(rest))
            detail = "default"
            if kind == "button": detail, _, rest = rest.partition(" ")
            number = next((number for number, shown in self.shown.items() if shown[0] == rest), None)
            if number is None: return "none"
            if kind == "dismiss": del self.shown[number]
        member, detail = ("NotificationClosed", android_notify.DISMISSED) if kind == "dismiss" else ("ActionInvoked", detail)
        self.signal(":1.1", android_notify.OBJECT, android_notify.SERVICE, member, [number, detail])
        return "done"

    def serve(self):
        while True:
            for ask in self.folder.glob("*.ask"):
                text = self.answer(ask.read_text())
                ask.unlink()
                ask.with_suffix(".part").write_text(text)
                ask.with_suffix(".part").rename(ask.with_suffix(".answer"))
            time.sleep(0.005)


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
        if what == "notes":
            android_settings.save(self.state / NAME, {"notifications": "allow"})
            os.environ["BIFROST_ANDROID_NOTIFICATIONS"] = "allow"  # as a start with that setting has it (android_settings.launch_changes)
            Desktop(self.state / NAME / "managed/rootfs/data/user/0" / NAME / "files/desk")  # which the app makes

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
    what.add_argument("--notes", action="store_const", dest="what", const="notes", help="notifications instead of its screens")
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
