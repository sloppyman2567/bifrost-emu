#!/usr/bin/env python3
"""Random OpenGL ES calls (Tests/Stress/Graphics), on this machine's driver and through Bifrost on the same driver: every picture, buffer,
answer and error has to be the same.

    python3 Scripts/Testing/gles_fuzz.py                          # the seeds of the test suite, a few seconds
    python3 Scripts/Testing/gles_fuzz.py --seed 5000 --minutes 10 # new seeds until the time is up
    python3 Scripts/Testing/gles_fuzz.py --seed 7 --seeds 1       # one again

Steps that change nothing about a difference are left out again, and the command that shows the rest is printed. It opens no window, but
keeps the graphics card busy: not while a game runs.
"""
import argparse
import concurrent.futures
import difflib
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

from linux_stress import ROOT, shrink

SOURCE = ROOT / "Tests/Stress/Graphics/gles.c"
HEADERS = ("EGL", "GLES2", "GLES3", "KHR")
SKIP = 77
UNSTEADY, DRIVER = "unsteady", "driver"


def build(folder, aarch64_cc):
    """The program for this machine and for AArch64, which takes the host's GL headers (they are the same for both)."""
    include = folder / "include"
    include.mkdir(exist_ok=True)
    for name in HEADERS:
        source = Path("/usr/include") / name
        if not source.is_dir():
            return f"no {source} (the OpenGL ES development headers)"
        if not (include / name).exists():
            (include / name).symlink_to(source)
    common = ["-std=gnu17", "-O1", "-w", str(SOURCE)]
    subprocess.run([os.environ.get("CC", "cc"), *common, "-o", str(folder / "host"), "-ldl"], check=True)
    subprocess.run([aarch64_cc, *common, "-static", "-I", str(include), "-o", str(folder / "guest")], check=True)
    return None


class Runner:
    def __init__(self, work, emulator, timeout):
        self.work, self.emulator, self.timeout = work, emulator, timeout

    def command(self, where, seed, steps, skipped=()):
        program = [str(self.work / "host")] if where == "host" else [str(self.emulator), str(self.work / "guest")]
        return [*program, str(seed), str(steps), *([",".join(map(str, sorted(skipped)))] if skipped else [])]

    def run(self, where, seed, steps, skipped=()):
        """The transcript's lines, with how the run ended as the last one."""
        environment = {k: v for k, v in os.environ.items() if not k.startswith("BIFROST_")}
        environment["BIFROST_JIT_DISK_CACHE_DIR"] = str(self.work / "cache")
        try:
            process = subprocess.run(self.command(where, seed, steps, skipped), stdin=subprocess.DEVNULL, capture_output=True,
                                     env=environment, timeout=self.timeout)
        except subprocess.TimeoutExpired as late:
            return [*(late.stdout or b"").decode(errors="replace").splitlines(), f"HANGS (over {self.timeout} s)"]
        lines = process.stdout.decode(errors="replace").splitlines()
        notes = [line for line in process.stderr.decode(errors="replace").splitlines() if "[crash]" in line or "thunk=" in line]
        return [*lines, *(notes[:4] if process.returncode else []), f"exit {process.returncode}"]


def check(runner, seed, steps, shrinks):
    """None when both agree, UNSTEADY when they do at another try, DRIVER when it crashes without Bifrost, or a report."""
    expected, got = runner.run("host", seed, steps), runner.run("bifrost", seed, steps)
    if expected[-1].startswith(("exit -", "HANGS")):  # Mesa's software renderer does in one of six
        return DRIVER
    if expected[-1] != "exit 0":
        return f"seed {seed}: fails without Bifrost, so the test is wrong: {expected[-2:]}"
    if got == expected:
        return None
    # Some drivers draw a few sequences in two ways, above all while the card is busy.
    again = [(runner.run("host", seed, steps), runner.run("bifrost", seed, steps)) for _ in range(6)]
    if got[-1] == "exit 0" and {tuple(one) for one, _ in again} & {tuple(other) for _, other in again}:
        return UNSTEADY
    count, skipped, note = steps, set(), ""
    if shrinks:
        def differs(out):
            return runner.run("host", seed, count, out) != runner.run("bifrost", seed, count, out)
        first = next((i for i, (a, b) in enumerate(zip(expected, got)) if a != b), 0)
        head = expected[first].split(" ")[0]
        if head.isdigit():  # nothing after the first difference can cause it
            count = int(head) + 1
            if not differs(set()):
                count = steps
        skipped = shrink(differs, count)
        less = runner.run("host", seed, count, skipped), runner.run("bifrost", seed, count, skipped)
        if less[0] != less[1]:
            expected, got = less
        else:  # it comes and goes: show what the whole run said
            count, skipped, note = steps, set(), " (not every time)"
    lines = difflib.unified_diff(expected, got, "this machine", "bifrost", lineterm="", n=3 if note else 30)
    return "\n".join([f"seed {seed}{note}:", *("    " + line[:400] for line in lines),
                      "  shown by: " + shlex.join(runner.command("bifrost", seed, count, skipped))])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--emu", type=Path, default=Path(os.environ.get("BIFROST_EMU", ROOT / "bifrost-emu")))
    parser.add_argument("--seed", type=int, default=1, help="the first seed")
    parser.add_argument("--seeds", type=int, default=40, help="how many")
    parser.add_argument("--minutes", type=float, help="go on with new seeds for this long")
    parser.add_argument("--steps", type=int, default=250)
    parser.add_argument("--jobs", type=int, default=4, help="sequences at once; they share one graphics card")
    parser.add_argument("--timeout", type=float, default=60)
    parser.add_argument("--no-shrink", action="store_true", help="show whole transcripts")
    parser.add_argument("--keep", type=Path, metavar="FOLDER", help="build here and leave the programs, to run one by hand")
    args = parser.parse_args()
    cc = os.environ.get("AARCH64_MUSL_CC") or str(ROOT / "Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc")
    if not shutil.which(cc):
        print("gles_fuzz: needs the musl cross compiler (make setup-tests)")
        return SKIP
    with tempfile.TemporaryDirectory(prefix="bifrost-gles-fuzz-") as temporary:
        work = (args.keep or Path(temporary)).resolve()
        work.mkdir(parents=True, exist_ok=True)
        missing = build(work, cc)
        if missing:
            print(f"gles_fuzz: {missing}")
            return SKIP
        runner = Runner(work, args.emu.resolve(), args.timeout)
        for where in ("host", "bifrost"):  # a headless build has no thunks, a machine without a card no driver
            first = runner.run(where, args.seed, 0)
            if first[-1] == f"exit {SKIP}":
                print(f"gles_fuzz: {where}: {first[0]}")
                return SKIP
        reports, done, unsteady, crashed, deadline, seed = 0, 0, [], [], time.monotonic() + (args.minutes or 0) * 60, args.seed
        with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
            while True:
                batch = {pool.submit(check, runner, one, args.steps, not args.no_shrink): one for one in range(seed, seed + args.seeds)}
                for future in concurrent.futures.as_completed(batch):
                    done += 1
                    if future.result() == UNSTEADY:
                        unsteady.append(batch[future])
                    elif future.result() == DRIVER:
                        crashed.append(batch[future])
                    elif future.result():
                        reports += 1
                        print(future.result(), flush=True)
                seed += args.seeds
                if time.monotonic() >= deadline:
                    break
    if unsteady:
        print(f"gles_fuzz: seeds that differ only now and then, from the driver or from Bifrost: {sorted(unsteady)}")
    if crashed:
        print(f"gles_fuzz: left out, the driver crashes or hangs without Bifrost too: {sorted(crashed)}")
    if len(crashed) == done:
        return SKIP
    print(f"gles_fuzz: {done - len(crashed)} sequences of {args.steps} steps, seeds {args.seed} to {seed - 1}: " + (f"{reports} DIFFER" if reports else "ALL PASS"))
    return 1 if reports else 0


if __name__ == "__main__":
    sys.exit(main())
