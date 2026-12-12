#!/usr/bin/env python3
"""Smoke-launch a pinned set of free Android apps in Asgard and report where each one first stops.

Each app is downloaded (pinned by SHA-256), installed into a state folder that holds nothing else of the user's,
started for a fixed time with frame tracing on, judged from its session logs and removed again. Every run opens real
windows on the desktop. A verdict says what the logs show: "presents" means frames reached the window, not that the
app works. Exit 0 requires every selected app to present without a detected helper crash (or every requested
download to verify with --fetch-only). Failure or incomplete coverage returns 1; invalid arguments return 2.
"""
import argparse
import http.client
import json
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time
import urllib.error
import uuid

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "Tools/Android"))
import download_progress  # noqa: E402

CORPUS = Path(__file__).with_name("android_smoke_apps.json")
DOWNLOAD_LIMIT = 512 << 20
LINE_LIMIT = 4096  # longer log lines are read in pieces: an app can print anything
PREPARE_SECONDS = 600  # the first start of an installed app also prepares it, before its time limit begins

CRASH = re.compile(r"APP_CRASH exceptionClassName=(.*)")
CRASH_MESSAGE = re.compile(r"APP_CRASH exceptionMessage=(.*)")
NATIVE = re.compile(r"(Fatal signal \d+.*|CANNOT LINK EXECUTABLE.*|java\.lang\.UnsatisfiedLinkError.*|"
                    r"Runtime aborting.*|\[crash\].*)")
PRESENT = re.compile(r"\[frame\] \S*Swap\S* n=\d+ |\[window-stats\] present ret=(?:0|1000001003) ")
PIXELS = re.compile(r"\[frame\] swap (\d+) surface \S+ \d+x\d+ rgba:((?: [0-9a-f]{8}){9})")
UNSUPPORTED = re.compile(r"SERVICE_CALL_UNSUPPORTED (.+)")
UNRESOLVED = re.compile(r"APP_ACTIVITY_UNRESOLVED .*?;action=([^;]+)")
TRACE_HEAD = re.compile(r"(?:[a-z]\w*\.)+[\w$]*(?:Exception|Error)(?::.*)?")  # the first line of a printed stack trace


def lines(path):
    try:
        with open(path, "rb") as stream:
            while raw := stream.readline(LINE_LIMIT):
                yield raw.decode("utf-8", "replace").rstrip("\n")
    except FileNotFoundError:
        return


def judge(directory):
    """The verdict for one finished run, from the files copied into `directory`."""
    try:
        session = json.loads((directory / "session.json").read_text())
    except (OSError, ValueError):
        session = {}
    if not isinstance(session, dict):
        session = {}
    found = {"resumed": False, "presents": 0, "colours": set(), "crash": None, "native": None, "stall": None,
             "unsupported": set(), "unresolved": set(), "trace": None, "helper": None}
    for name in ("stdout.log", "logd.log"):
        head = None
        for line in lines(directory / name):
            if head and line.startswith("\tat "):
                found["trace"] = head
            head = line if TRACE_HEAD.fullmatch(line) else None
            if line == "APP_RESUMED":
                found["resumed"] = True
            elif PRESENT.search(line):
                found["presents"] += 1
            elif match := PIXELS.search(line):
                found["colours"].update(match[2].split())
            elif match := CRASH.search(line):
                found["crash"] = found["crash"] or match[1]
            elif (match := CRASH_MESSAGE.search(line)) and found["crash"] and ": " not in found["crash"]:
                found["crash"] += ": " + match[1]
            elif match := UNSUPPORTED.search(line):
                found["unsupported"].add(match[1])
            elif match := UNRESOLVED.search(line):
                found["unresolved"].add(match[1])
            elif line.startswith("APP_MAIN_STALL "):
                found["stall"] = line
            elif line.startswith("APP_MAIN_STALL_END"):
                found["stall"] = None
            if match := NATIVE.search(line):
                found["native"] = found["native"] or match[1]
    for path in sorted((directory / "processes").rglob("*.log")):
        for line in lines(path):
            if match := (CRASH.search(line) or NATIVE.search(line)):
                found["helper"] = found["helper"] or f"{path.name}: {match[1]}"
    state, code = session.get("state"), session.get("exit_code")
    if found["crash"]:
        verdict, detail = "java-crash", found["crash"]
    elif found["native"]:
        verdict, detail = "native-crash", found["native"]
    elif not state:
        verdict, detail = "missing-session", "missing or invalid session record"
    elif state != "timed_out":
        why = session.get("error") or (found["trace"] and "last stack trace: " + found["trace"])
        verdict, detail = "ended-early", f"session {state or 'missing'}, exit {code}" + (f"; {why}" if why else "")
    elif not found["resumed"]:
        verdict, detail = "no-activity", "alive at the time limit without a resumed Activity"
    elif not found["presents"]:
        verdict, detail = "no-frames", "resumed, but nothing was presented"
    elif found["stall"]:
        verdict, detail = "main-stall", found["stall"]
    elif len(found["colours"]) == 1:
        verdict, detail = "one-colour", f"every sampled frame was {next(iter(found['colours']))} at all nine points"
    else:
        verdict, detail = "presents", f"{found['presents']} presents"
    return {"verdict": verdict, "detail": detail[:300], "presents": found["presents"], "resumed": found["resumed"],
            "unsupported": sorted(found["unsupported"]), "unresolved": sorted(found["unresolved"]),
            "helper": found["helper"]}


def fetch(corpus, entry, work):
    """The app's APK, downloaded once into a directory of its own and checked against the pinned SHA-256."""
    destination = work / "apks" / entry["package"] / entry["file"]
    check = download_progress.sha256_check(entry["sha256"], entry["file"])
    if destination.is_file():
        check(destination)
        return destination
    try:
        download_progress.fetch(f"{corpus['repository']}/{entry['file']}", destination, entry["package"],
                                DOWNLOAD_LIMIT, check=check)
    except urllib.error.HTTPError as error:
        if error.code != 404:
            raise
        # The repository keeps only recent versions; older ones move to its archive.
        download_progress.fetch(f"{corpus['archive']}/{entry['file']}", destination, entry["package"],
                                DOWNLOAD_LIMIT, check=check)
    return destination


def asgard(options, *words, prefix=(), timeout=PREPARE_SECONDS, debug=None):
    """One Asgard command on the smoke state folder; returns (status, output)."""
    command = [*prefix, sys.executable, str(ROOT / "Scripts/Android/asgard.py"), "--state-root", str(options.state),
               "--emu", str(options.emu), *(["--debug", debug] if debug else []), *words]
    with subprocess.Popen(command, cwd=ROOT, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, start_new_session=True) as process:
        try:
            output, _ = process.communicate(timeout=timeout)
            status = process.returncode
        except BaseException as error:
            os.killpg(process.pid, signal.SIGKILL)
            output, _ = process.communicate()
            if not isinstance(error, subprocess.TimeoutExpired):
                raise
            status = 124
    return status, output.decode("utf-8", "replace")


def capped_scope(options):
    """A systemd user scope that caps one app's memory, swap and tasks, so a runaway app cannot take the desktop
    down. Without a systemd user manager the app runs uncapped, and the run says so. The unit name must not look
    like an application's, or the session supervisor moves itself out of it (android_sessions.app_scope_name)."""
    command = ["systemd-run", "--user", "--scope", "--quiet", "--collect", f"--unit=bifrost-smoke-{uuid.uuid4().hex}",
               "-p", f"MemoryMax={options.memory}", "-p", "MemorySwapMax=0", "-p", "TasksMax=4096", "--"]
    if shutil.which("systemd-run"):
        probe = [word for word in command if not word.startswith("--unit=")]
        if subprocess.run([*probe, "true"], capture_output=True).returncode == 0:
            return command
    print("warning: no systemd user scope here; the app runs without memory or task limits", flush=True)
    return []


def run_app(options, entry, apk, directory):
    package = entry["package"]
    directory.mkdir(parents=True)
    status, output = asgard(options, "install", str(apk))
    (directory / "install.log").write_text(output)
    if status:
        return {"verdict": "install-failed", "detail": f"exit {status}; see install.log"}
    try:
        # An app reads the desktop's clipboard while its window has focus: not for apps picked off a list.
        status, output = asgard(options, "config", package, "clipboard", "off")
        if status:
            return {"verdict": "run-failed", "detail": f"could not disable clipboard (exit {status})"}
        session = uuid.uuid4().hex
        status, output = asgard(options, "run", "--timeout", str(options.seconds), "--session-id", session, package,
                                prefix=capped_scope(options), timeout=options.seconds + PREPARE_SECONDS,
                                debug=",".join(filter(None, ("frame", options.debug))))
        (directory / "run.log").write_text(output)
        source = options.state / package / "managed/sessions" / session
        for name in ("stdout.log", "logd.log", "launcher.log", "session.json"):
            if (source / name).is_file():
                shutil.copyfile(source / name, directory / name)
        if (source / "processes").is_dir():
            for path in (source / "processes").rglob("*.log"):
                if path.is_file() and not path.is_symlink():
                    target = directory / "processes" / path.relative_to(source / "processes")
                    target.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(path, target)
        result = judge(directory)
        if result["verdict"] == "missing-session":
            result["detail"] += f" (exit {status}; see run.log)"
        elif result["verdict"] == "presents" and status not in (0, 124):
            return {"verdict": "run-failed", "detail": f"launcher exited {status}; see run.log"}
        return result
    finally:
        asgard(options, "realm", "stop", "--force", timeout=60)
        if not options.keep:
            asgard(options, "uninstall", "--yes", package, timeout=120)


def report(results):
    width = max(len(entry["package"]) for entry in results)
    for entry in results:
        print(f"{entry['package']:<{width}}  {entry['verdict']:<14} {entry.get('detail', '')}")
    for entry in results:
        if entry.get("helper"):
            print(f"{entry['package']}: a helper process failed: {entry['helper']}")
    for key, title in (("unsupported", "Unsupported service calls"), ("unresolved", "Intents nothing answered")):
        apps = {}
        for entry in results:
            for name in entry.get(key) or ():
                apps.setdefault(name, []).append(entry["package"])
        if apps:
            print(f"\n{title}, by number of apps:")
            for name, packages in sorted(apps.items(), key=lambda item: (-len(item[1]), item[0])):
                print(f"{len(packages):3}  {name}")
    return int(any(entry["verdict"] != "presents" or entry.get("helper") for entry in results))


def save(run, results):
    # Record the entire selection before the first download. An interrupted run
    # must not look like a shorter, successful one, even on the next --judge.
    temporary = run / "results.json.tmp"
    temporary.write_text(json.dumps(results, indent=1) + "\n")
    temporary.replace(run / "results.json")


def rejudge(directory, previous):
    # A failure before launch cannot be reconstructed from a session. Do not
    # promote a saved success when its logs are gone, or use stale logs for an
    # app that was never run. Older runs may not have results.json at all.
    if previous.get("verdict") in ("fetch-failed", "install-failed", "run-failed", "not-run"):
        return previous
    if not (directory / "session.json").is_file() and previous.get("verdict") not in (None, "presents"):
        return previous
    result = judge(directory)
    # Missing helper logs must not turn a recorded helper crash into a pass.
    result["helper"] = result.get("helper") or previous.get("helper")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0],
                                     epilog="Exit 0: all selected apps presented without a detected helper crash "
                                            "(--fetch-only: all verified). Not a playability test. "
                                            "Exit 1: failure or missing coverage. Exit 2: invalid arguments.")
    parser.add_argument("--corpus", type=Path, default=CORPUS,
                        help="app list (for --judge, only used if results.json is absent)")
    parser.add_argument("--work", type=Path, default=ROOT / "build/android-smoke", help="downloads, state and results")
    parser.add_argument("--emu", type=Path, default=ROOT / "bifrost-emu")
    parser.add_argument("--seconds", type=int, default=60, help="how long each app runs")
    parser.add_argument("--memory", default="8G", help="memory limit of each app's systemd scope")
    parser.add_argument("--only", help="regular expression over package names")
    parser.add_argument("--debug", default="", metavar="CHANNELS", help="more asgard --debug channels, such as fault")
    parser.add_argument("--keep", action="store_true", help="leave the apps installed")
    parser.add_argument("--fetch-only", action="store_true", help="download the apps and stop")
    parser.add_argument("--judge", type=Path, metavar="RUN", help="judge a finished run's logs again; starts nothing")
    options = parser.parse_args()
    if options.seconds < 1:
        parser.error("--seconds must be at least 1")
    if options.judge and options.fetch_only:
        parser.error("--judge and --fetch-only are mutually exclusive")
    try:
        selected = re.compile(options.only or "")
    except re.error as error:
        parser.error(str(error))
    options.work = options.work.resolve()
    options.emu = options.emu.resolve()
    options.state = options.work / "state"
    saved = options.judge and options.judge / "results.json"
    try:
        if saved and saved.is_file():
            # Historical package identities and versions belong to the run,
            # not today's corpus. Ignore leftover, unselected directories.
            entries = json.loads(saved.read_text())
        else:
            corpus = json.loads(options.corpus.read_text())
            entries = corpus["apps"]
        apps = [e for e in entries if selected.search(e["package"])]
        if any(not re.fullmatch(r"[a-zA-Z0-9_]+(?:[.][a-zA-Z0-9_]+)*", e["package"]) for e in apps):
            raise ValueError("invalid package")
        if options.judge and not saved.is_file():
            apps = [e for e in apps if (options.judge / e["package"]).is_dir()]
    except (OSError, ValueError, TypeError, KeyError) as error:
        print(f"Cannot read smoke selection ({type(error).__name__})", file=sys.stderr)
        return 1
    if not apps:
        if options.judge:
            print("No matching smoke results", file=sys.stderr)
            return 1
        parser.error("no app matches")
    if options.judge:
        results = []
        for entry in apps:
            package = entry["package"]
            try:
                result = rejudge(options.judge / package, entry)
            except OSError as error:
                result = {"verdict": "read-failed", "detail": type(error).__name__}
            results.append(dict(result, package=package))
        return report(results)

    results = [dict(package=e["package"], kind=e.get("kind", "app"), version=e.get("version"),
                    verdict="not-run", detail="incomplete run") for e in apps]
    if not options.fetch_only:
        run = options.work / "results" / (time.strftime("%Y%m%d-%H%M%S") + "-" + uuid.uuid4().hex[:8])
        run.mkdir(parents=True)
        save(run, results)
    for entry, row in zip(apps, results):
        print(f"== {row['package']} ({row['kind']})", flush=True)
        stage = "fetch"
        try:
            apk = fetch(corpus, entry, options.work)
            if options.fetch_only:
                result = {"verdict": "verified", "detail": "SHA-256 matched"}
            else:
                stage = "run"
                result = run_app(options, entry, apk, run / entry["package"])
        except (OSError, ValueError, RuntimeError, KeyError, http.client.HTTPException, subprocess.SubprocessError) as error:
            # Never include raw launcher output, URLs or session data here.
            result = {"verdict": stage + "-failed", "detail": type(error).__name__}
        row.update(result)
        print(f"   {result['verdict']}: {result['detail']}", flush=True)
        if not options.fetch_only:
            save(run, results)
    if options.fetch_only:
        return int(any(row["verdict"] != "verified" for row in results))
    print(f"\nLogs: {run}")
    return report(results)


if __name__ == "__main__":
    raise SystemExit(main())
