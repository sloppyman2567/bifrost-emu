#!/usr/bin/env python3
"""Random sequences of Linux calls (Tests/Stress), on this machine's kernel and on Bifrost, which must answer the same:
its JIT, its interpreter, and its JIT as Asgard starts an Android app's process.

    python3 Scripts/Testing/linux_stress.py                       # every pattern, a few seeds, about a minute
    python3 Scripts/Testing/linux_stress.py --minutes 30          # new seeds until the time is up
    python3 Scripts/Testing/linux_stress.py --pattern memory --seed 7 --seeds 200 --steps 400

Steps that change nothing about a difference are left out again, and the command that shows the rest is printed. The
programs see the disk read-only except for their own folder (bubblewrap), because a random path can lead anywhere.
"""
import argparse
import concurrent.futures
import difflib
import os
from pathlib import Path
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]
SOURCES = ROOT / "Tests/Stress"
# Steps a run: enough for state to build up, few enough to find out what matters. A threads step is a whole workload.
PATTERNS = {"memory": 250, "files": 250, "signals": 200, "processes": 80, "descriptors": 300, "threads": 8}
SELF_CHECKING = {"threads"}  # no fixed order to compare: a run passes when it says "ok" everywhere
ENGINES = {"jit": [], "interp": ["--no-jit"], "asgard": ["--android-runtime", "--android-app-id", "10123", "--rootfs"]}


def build(folder, aarch64_cc):
    sources = sorted(map(str, SOURCES.glob("*.c")))
    common = ["-std=gnu17", "-O1", "-pthread", "-w"]
    for command in ([os.environ.get("CC", "cc"), *common, "-o", str(folder / "host"), *sources],
                    [aarch64_cc, *common, "-static", "-o", str(folder / "guest"), *sources]):
        subprocess.run(command, check=True)


class Runner:
    def __init__(self, work, emulator, timeout):
        self.work, self.emulator, self.timeout = work, emulator, timeout

    def command(self, engine, pattern, seed, steps, skipped, app=False, root="ROOT"):
        if engine == "host":
            program = [str(self.work / "host")]
        elif engine == "asgard":  # an app's process: its own root, and the program in it
            program = [str(self.emulator), *ENGINES[engine], str(root), "/stress"]
        else:
            program = [str(self.emulator), *ENGINES[engine], str(self.work / "guest")]
        return [*program, "app:" * app + pattern, str(seed), str(steps), *([",".join(map(str, sorted(skipped)))] if skipped else [])]

    def run(self, engine, pattern, seed, steps, skipped=(), app=False):
        """The transcript's lines, with how the run ended as the last one. `app`: only what an Android app may do."""
        folder = Path(tempfile.mkdtemp(prefix=f"{pattern}-", dir=self.work / "runs"))
        inside = folder / "1/2/3/4"  # the same few names above the tree on both sides
        inside.mkdir(parents=True)
        if engine == "asgard":
            os.link(self.work / "guest", folder / "stress")
        command = ["bwrap", "--ro-bind", "/", "/", "--dev-bind", "/dev", "/dev", "--proc", "/proc", "--bind", str(folder), str(folder),
                   "--chdir", str(inside), "--unshare-pid", "--die-with-parent", "--",
                   *self.command(engine, pattern, seed, steps, skipped, app, folder)]
        environment = {k: v for k, v in os.environ.items() if not k.startswith("BIFROST_")}
        environment["TMPDIR"] = str(inside)
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                   env=environment, start_new_session=True)
        try:
            out, err = process.communicate(timeout=self.timeout)
            ending = f"exit {process.returncode}"
        except subprocess.TimeoutExpired:
            os.killpg(process.pid, signal.SIGKILL)
            out, err = process.communicate()
            ending = f"HANGS (over {self.timeout} s)"
        finally:
            shutil.rmtree(folder, ignore_errors=True)
        lines = out.decode(errors="replace").splitlines()
        notes = [line for line in err.decode(errors="replace").splitlines() if "BROKEN" in line or "[crash]" in line]
        return [*lines, *(notes[:4] if ending != "exit 0" else []), ending]


def same(pattern, expected, got):
    if pattern in SELF_CHECKING:
        return got[-1] == "exit 0" and not any("FAILED" in line for line in got)
    return expected == got


def shrink(differs, steps):
    """The fewest steps that still differ (ddmin over the steps, each of which keeps its own random numbers)."""
    kept, size = list(range(steps)), max(1, steps // 2)
    while True:
        at, removed = 0, False
        while at < len(kept):
            trial = kept[:at] + kept[at + size:]
            if trial and differs(set(range(steps)) - set(trial)):
                kept, removed = trial, True
            else:
                at += size
        if size == 1 and not removed:
            return set(range(steps)) - set(kept)
        size = max(1, size // 2)


def check(runner, pattern, seed, steps, engines, shrinks):
    """None when all agree, or a report."""
    references = {}
    for engine in engines:
        app = engine == "asgard"

        def run(where, count, skipped=()):
            return runner.run(where, pattern, seed, count, skipped, app)
        if app not in references:
            expected = run("host", steps)
            if pattern in SELF_CHECKING:
                if not same(pattern, None, expected):
                    return f"{pattern} seed {seed}: fails on this machine's own kernel, so the test is wrong: {expected[-3:]}"
            elif expected != run("host", steps) or expected[-1] != "exit 0":
                return f"{pattern} seed {seed}: this machine's own kernel gives two answers, so the test is wrong: {expected[-3:]}"
            references[app] = expected
        expected = references[app]
        got = run(engine, steps)
        if same(pattern, expected, got):
            continue
        count, skipped, note = steps, set(), ""
        whole = expected, got
        if shrinks and pattern not in SELF_CHECKING:
            first = next((i for i, (a, b) in enumerate(zip(expected, got)) if a != b), len(expected) - 1)
            head = expected[first].split(" ")[0]

            def differs(out):
                return run("host", count, out) != run(engine, count, out)
            if head.isdigit():  # nothing after the first difference can cause it
                count = int(head) + 1
                if not differs(set()):
                    count = steps
            skipped = shrink(differs, count)
            expected, got = run("host", count, skipped), run(engine, count, skipped)
            if same(pattern, expected, got):  # it comes and goes: show what the whole run said
                (expected, got), count, skipped, note = whole, steps, set(), " (not every time)"
        lines = (got if pattern in SELF_CHECKING else
                 difflib.unified_diff(expected, got, "this machine", f"bifrost {engine}", lineterm="", n=3 if note else 30))
        return "\n".join([f"{pattern} seed {seed}, {engine}{note}:", *("    " + line for line in lines), "  shown by: " + shlex.join(
            runner.command(engine, pattern, seed, count, skipped, app))])
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--emu", type=Path, default=Path(os.environ.get("BIFROST_EMU", ROOT / "bifrost-emu")))
    parser.add_argument("--pattern", action="append", choices=PATTERNS, help="only this one (repeatable)")
    parser.add_argument("--engine", action="append", choices=ENGINES, help="only this one (repeatable)")
    parser.add_argument("--seed", type=int, default=1, help="the first seed")
    parser.add_argument("--seeds", type=int, default=8, help="seeds of each pattern")
    parser.add_argument("--minutes", type=float, help="go on with new seeds for this long")
    parser.add_argument("--steps", type=int)
    parser.add_argument("--jobs", type=int, default=max(1, (os.cpu_count() or 2) // 2))
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--no-shrink", action="store_true", help="show whole transcripts")
    parser.add_argument("--keep", type=Path, metavar="FOLDER", help="build here and leave the programs, to run one by hand")
    args = parser.parse_args()
    # The programs inherit what is ignored here, as under nohup, and then wait for a process that such a signal should have ended.
    for ignored in (signal.SIGHUP, signal.SIGINT, signal.SIGQUIT): signal.signal(ignored, signal.SIG_DFL)
    cc = os.environ.get("AARCH64_MUSL_CC") or str(ROOT / "Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc")
    if not shutil.which(cc) or not shutil.which("bwrap") or subprocess.run(
            ["bwrap", "--ro-bind", "/", "/", "--unshare-pid", "--proc", "/proc", "true"], capture_output=True).returncode:
        print("linux_stress: needs the musl cross compiler (make setup-tests) and a working bwrap (bubblewrap)")
        return 77
    patterns, engines = args.pattern or list(PATTERNS), args.engine or list(ENGINES)
    with tempfile.TemporaryDirectory(prefix="bifrost-linux-stress-") as temporary:
        work = (args.keep or Path(temporary)).resolve()
        (work / "runs").mkdir(parents=True, exist_ok=True)
        build(work, cc)
        runner = Runner(work, args.emu.resolve(), args.timeout)
        reports, done, deadline = [], 0, time.monotonic() + (args.minutes or 0) * 60
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            seed = args.seed
            while True:
                batch = [pool.submit(check, runner, pattern, one, args.steps or PATTERNS[pattern], engines, not args.no_shrink)
                         for one in range(seed, seed + args.seeds) for pattern in patterns]
                for future in concurrent.futures.as_completed(batch):
                    done += 1
                    if future.result():
                        reports.append(future.result())
                        print(future.result(), flush=True)
                seed += args.seeds
                if time.monotonic() >= deadline:
                    break
    print(f"linux_stress: {done} sequences on {', '.join(engines)}, seeds {args.seed} to {seed - 1}: "
          + ("ALL PASS" if not reports else f"{len(reports)} DIFFER"))
    return 1 if reports else 0


if __name__ == "__main__":
    sys.exit(main())
