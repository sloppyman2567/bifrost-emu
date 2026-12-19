"""Record and check which checkout sources a host Bifrost build used."""

import hashlib
import json
import os
import pwd
import re
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SUFFIX = ".build-info.json"
MAX_RECORD_BYTES = 1024 * 1024
HOST_SOURCE_SUFFIXES = {".cpp", ".cc", ".cxx", ".c", ".hpp", ".hh", ".h", ".inc", ".S"}
# Folders whose sources make compiles: Bifrost's own and the CPU core's (External/frostjit, see frostjit.mk).
SOURCE_ROOTS = ("Source", "External/frostjit/Source")
BUILD_INPUT_DIRS = SOURCE_ROOTS + ("Include", "External/frostjit/Include", "Plugins")


def git(root, *args):
    # Never pick up an enclosing repository, an injected index, or a
    # configured filesystem monitor. Even a dry run must not refresh a real index.
    env = {key: value for key, value in os.environ.items()
           if key not in ("GIT_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_COMMON_DIR")}
    options = {}
    if os.geteuid() == 0:
        info = root.stat()
        if info.st_uid != 0:
            # sudo make install checks a user's checkout without bypassing
            # Git's ownership check or running checkout tools as that user's root.
            owner = pwd.getpwuid(info.st_uid)
            env.update(HOME=owner.pw_dir, USER=owner.pw_name, LOGNAME=owner.pw_name)
            options.update(user=info.st_uid, group=info.st_gid,
                           extra_groups=os.getgrouplist(owner.pw_name, info.st_gid))
    return subprocess.check_output(["git", "--no-optional-locks", "-c", "core.fsmonitor=false",
                                    "-C", root, *args], stderr=subprocess.DEVNULL, env=env, timeout=5, **options)


def checkout(root):
    if not (root / ".git").exists() or os.environ.get("GIT_DIR") == "/dev/null":
        return None
    try:
        if Path(os.fsdecode(git(root, "rev-parse", "--show-toplevel")).rstrip("\n")).resolve() != root.resolve():
            return None
        revision = git(root, "rev-parse", "--verify", "HEAD").decode("ascii").strip()
        if not re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", revision):
            return None
        entries = git(root, "ls-files", "--cached", "-z", "--", "Makefile", "External/frostjit/frostjit.mk",
                      *BUILD_INPUT_DIRS)
    except (OSError, KeyError, UnicodeError, subprocess.SubprocessError):
        return None
    files = set()
    for relative in set(entries.rstrip(b"\0").split(b"\0")) - {b""}:
        path = Path(os.fsdecode(relative))
        if path in (Path("Makefile"), Path("External/frostjit/frostjit.mk")) or path.suffix in HOST_SOURCE_SUFFIXES:
            files.add(path)
    # Make discovers local translation units as well as tracked sources; an
    # untracked .cpp under a source root or a local header in its include roots can
    # affect the build. Do not scan arbitrary checkout files or documentation.
    for directory in BUILD_INPUT_DIRS:
        for source in (root / directory).rglob("*"):
            path = source.relative_to(root)
            if (path.suffix in HOST_SOURCE_SUFFIXES - {".cpp"} or
                    (path.suffix == ".cpp" and directory in SOURCE_ROOTS and
                     path.parts[:3] != ("Source", "System", "API"))):
                files.add(path)
    return revision, sorted(files, key=os.fsencode)


def tracked_files(root, paths):
    for path in paths:
        source = root / path
        try:
            info = source.lstat()
        except FileNotFoundError:
            continue  # a removed source doesn't participate in the build
        if not stat.S_ISREG(info.st_mode) or not source.resolve().is_relative_to(root):
            continue  # never follow a changed symlink outside the checkout
        yield source, info


def regular_stream(path):
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_CLOEXEC)
    stream = os.fdopen(fd, "rb")
    if not stat.S_ISREG(os.fstat(fd).st_mode):
        stream.close()
        raise OSError("not a regular file")
    return stream


def digest(path):
    with regular_stream(path) as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def source_snapshot(root, paths):
    return {str(source.relative_to(root)): (digest(source), info.st_mtime_ns)
            for source, info in tracked_files(root, paths)}


def stamp(root, executable, previous, objects):
    checked = checkout(root)
    if checked is None:
        return
    revision, paths = checked
    inputs = source_snapshot(root, paths)
    sources = {name: digest_ for name, (digest_, _) in inputs.items()}
    prior = recorded_build(previous)
    if previous.exists():
        previous_time = previous.stat().st_mtime_ns
        object_times = [obj.stat().st_mtime_ns for obj in objects]
        rebuilt_all = bool(object_times) and min(object_times) > previous_time
        if prior is None:
            # An incremental relink on a legacy build cannot certify old objects.
            if not rebuilt_all:
                return
        elif sources != prior["sources"] and not rebuilt_all:
            newer_objects = [mtime for mtime in object_times if mtime > previous_time]
            changed = {name for name in sources.keys() | prior["sources"].keys()
                       if sources.get(name) != prior["sources"].get(name)}
            if not newer_objects:
                # No fresh object can have incorporated any edits. Keep the
                # old record attached to this equivalent build, not a new match.
                sources, revision = prior["sources"], prior["revision"]
            elif any(name not in inputs or not previous_time < inputs[name][1] <= max(newer_objects)
                     for name in changed):
                # Some inputs were deleted, backdated or changed too late for
                # Make to reliably recompile them. Stay unverified.
                return
    elif not objects or min(obj.stat().st_mtime_ns for obj in objects) < max(
            (mtime for _, mtime in inputs.values()), default=0):
        # Even without a prior binary, the newest input must predate the
        # linked objects to stamp the first link of an existing object tree.
        return
    record = {"revision": revision, "sources": sources, "binary": digest(executable)}
    payload = json.dumps(record, sort_keys=True).encode() + b"\n"
    if len(payload) > MAX_RECORD_BYTES:
        return
    sidecar = executable.with_name(executable.name + SUFFIX)
    with tempfile.NamedTemporaryFile(dir=executable.parent, delete=False) as stream:
        pending = Path(stream.name)
        try:
            stream.write(payload)
            stream.close()
            pending.replace(sidecar)
        finally:
            pending.unlink(missing_ok=True)


def recorded_build(executable):
    sidecar = executable.with_name(executable.name + SUFFIX)
    try:
        with regular_stream(sidecar) as stream:
            raw = stream.read(MAX_RECORD_BYTES + 1)
        if len(raw) > MAX_RECORD_BYTES:
            return None
        record = json.loads(raw)
        if (isinstance(record, dict) and re.fullmatch(r"[0-9a-f]{40}|[0-9a-f]{64}", record.get("revision", ""))
                and isinstance(record.get("sources"), dict)
                and all(re.fullmatch(r"[0-9a-f]{64}", item) for item in record["sources"].values())
                and record.get("binary") == digest(executable)):
            return record
    except (OSError, ValueError, TypeError):
        pass
    return None


def freshness(root, executable):
    """Return (advisory, differs) for a Git checkout, or None outside one."""
    checked = checkout(root)
    if checked is None:
        return None
    revision, paths = checked
    record = recorded_build(executable)
    try:
        if record:
            if record["sources"] == {name: value for name, (value, _) in source_snapshot(root, paths).items()}:
                return "", False
            return (f"has different recorded source files (recorded at {record['revision'][:8]}, "
                    f"current checkout {revision[:8]})."), True
        mtime = executable.stat().st_mtime_ns
        for source, info in tracked_files(root, paths):
            if info.st_mtime_ns > mtime:
                return f"is older than {source.relative_to(root)}; its build sources could not be verified.", True
    except OSError:
        pass
    return "could not be verified against this checkout (no matching build record).", False


def main():
    if sys.version_info < (3, 11):
        return 2  # standalone Make builds can use the older timestamp check
    command, name, *args = sys.argv[1:]
    executable = Path(name)
    if command == "stamp":
        try:
            stamp(ROOT, executable, Path(args[0]), list(map(Path, args[1:])))
        except (IndexError, OSError, ValueError):
            pass  # metadata is optional; a build should still work without it
        return 0
    result = freshness(ROOT, executable)
    if result is None:
        return 2  # caller retains the source-archive install semantics
    message, different = result
    if message:
        label = "error" if different and args == ["--strict"] else "note"
        print(f"{label}: existing bifrost-emu at {executable} {message}", file=sys.stderr)
        if args == ["--strict"]:
            print("  Run make as your user first, then sudo make install. If Make has nothing to do, run make -B.", file=sys.stderr)
        else:
            print("  Run make first, then repeat the same install command to use a new build. If Make has nothing to do, run make -B.", file=sys.stderr)
    return 3 if different and args == ["--strict"] else 0


if __name__ == "__main__":
    sys.exit(main())
