"""An app's recorded benchmarks: the frame times F9 saves from a game's window (Source/System/Graphics/Display/Benchmark.cpp).

Two recordings of a game are never the same run, so a comparison takes several on each side and says how far they lie apart."""
import json
from pathlib import Path
import re

FOLDER = "benchmarks"
# What a comparison shows: name, how to read it from a recording, unit, digits, and whether more is better.
FIGURES = (("Average", lambda r: r["fps"], "FPS", 1, True),
           ("1% low", lambda r: r["low_1"], "FPS", 1, True),
           ("0.1% low", lambda r: r["low_01"], "FPS", 1, True),
           ("Longest frame", lambda r: r["longest_ms"], "ms", 1, False),
           ("Frames over 25 ms, a minute", lambda r: a_minute(r, "over_25"), "", 1, False),
           ("Frames over 50 ms, a minute", lambda r: a_minute(r, "over_50"), "", 1, False),
           ("CPU a frame, busiest thread", lambda r: r.get("busiest_ms"), "ms", 2, False),
           ("CPU a frame, all threads", lambda r: r.get("process_ms"), "ms", 2, False))
def graphics(recording):
    """The graphics API. Before 2.6.0 a recording of an Android app also named the way to the window: "Android EGL (OpenGL ES)"."""
    backend = recording.get("backend") or ""
    if not backend.startswith("Android "): return backend
    return "Vulkan" if "Vulkan" in backend else "OpenGL ES" if "EGL" in backend or "OpenGL ES" in backend else backend


# What must be alike for a comparison to be about Bifrost.
CONDITIONS = (("window size", lambda r: "{} x {}".format(*r["window"])), ("graphics", graphics),
              ("graphics card", lambda r: r.get("gpu")), ("processor", lambda r: r.get("cpu")),
              ("game version", lambda r: r["launch"].get("version")), ("spoofed as", lambda r: r["launch"].get("device", {}).get("Spoofed as")),
              ("device", lambda r: r["launch"].get("device", {}).get("Device the app saw")),
              ("settings", lambda r: ", ".join(f"{k} {str(v).lower()}" for k, v in sorted(r["launch"].get("settings", {}).items())) or "none"),
              ("busiest thread", lambda r: r.get("busiest_thread")),
              ("kind of recording", lambda r: "profile" if r.get("profile") else "benchmark"))


def a_minute(recording, key):
    return recording[key] * 60 / recording["seconds"] if recording["seconds"] else None


def low_rate(frame_ms, one_in):
    """The same as in Benchmark.cpp: the frame rate that one in `one_in` frames falls to or below."""
    ms = sorted(frame_ms, reverse=True)[max(1, len(frame_ms) // one_in) - 1]
    return 1000 / ms if ms > 0 else 0.0


def load(path):
    """One recording, or None for a file that isn't one."""
    try:
        data = json.loads(Path(path).read_text())
        if data["format"] not in (1, 2) or not data["frame_ms"]: return None
        # Format 1 averaged all of the slowest 1%, where a few freezes hid the rest of the run.
        if data["format"] == 1: data.update(low_1=low_rate(data["frame_ms"], 100), low_01=low_rate(data["frame_ms"], 1000))
        for key in ("fps", "low_1", "low_01", "longest_ms", "seconds", "over_25", "over_50", "over_100"): float(data[key])
        str(data["bifrost"]), str(data["started"]), data["window"][1]
    except (OSError, ValueError, KeyError, IndexError, TypeError): return None
    try: launch = json.loads(data.get("launch") or "{}")
    except ValueError: launch = {}
    return {**data, "launch": launch if isinstance(launch, dict) else {}, "file": str(path)}


def recordings(app):
    """An app's recordings, the oldest first: its number in the list is its place here."""
    found = [data for path in sorted((Path(app) / FOLDER).glob("*.json")) if (data := load(path))]
    return sorted(found, key=lambda data: (data["started"], data["file"]))


def select(found, text):
    """The recordings `text` names: numbers ("3", "1-3", "1,4") or a Bifrost version ("2.4.0") for all of that version's."""
    if re.fullmatch(r"\d+\.\d+[\w.-]*", text):
        chosen = [data for data in found if data["bifrost"] == text and not data.get("profile")]     # a profile slows itself down a little
        if not chosen: raise ValueError(f"No benchmark was recorded with Bifrost {text}")
        return chosen
    numbers = []
    for part in text.split(","):
        ends = re.fullmatch(r"(\d+)(?:-(\d+))?", part.strip())
        if not ends: raise ValueError(f"Not a benchmark: {text!r}. Give numbers from the list (3, 1-3 or 1,4) or a Bifrost version")
        numbers += range(int(ends[1]), int(ends[2] or ends[1]) + 1)
    for number in numbers:
        if not 1 <= number <= len(found): raise ValueError(f"There is no benchmark {number}; the list has {len(found)}")
    return [found[number - 1] for number in dict.fromkeys(numbers)]


def length(seconds):
    return f"{int(seconds) // 60}:{int(seconds) % 60:02}"


def listing(found):
    """The table of `asgard benchmark APP`."""
    lines = [f"{'':>3}  {'recorded':<16}  {'Bifrost':<9} {'length':>6} {'FPS':>6} {'1% low':>6} {'longest':>9} {'CPU a frame':>12}"]
    for number, r in enumerate(found, 1):
        cpu = f"{r['busiest_ms']:.2f} ms" if r.get("busiest_ms") is not None else "-"
        lines.append(f"{number:>3}  {r['started'][:16]:<16}  {r['bifrost']:<9} {length(r['seconds']):>6} {r['fps']:>6.1f} {r['low_1']:>6.1f} "
                     f"{r['longest_ms']:>6.1f} ms {cpu:>12}" + ("  profile" if r.get("profile") else ""))
    return lines


def usage(r):
    """How busy the computer was on average, and the most memory the emulator held; only what was measured."""
    parts = [f"{name} {r[key]:.0f}%" for name, key in (("processor", "cpu_percent"), ("graphics card", "gpu_percent")) if r.get(key) is not None]
    held = [f"{r[key] / 1e9:.1f} GB {name}" for name, key in (("RAM", "ram"), ("VRAM", "vram")) if r.get(key)]
    return [f"In use on average: {', '.join(parts)}"] * bool(parts) + [f"Most memory held by Bifrost: {', '.join(held)}"] * bool(held)


def held_up(r):
    """What the frames were held up by (Source/System/Core/FrameTrace.hpp): frames of each kind, and (thread, what, ms in a
    normal frame, ms in a slow one), what slow frames have most more of first. None for a recording without it."""
    found = r.get("held_up")
    try:
        parts = [(str(p["thread"]), str(p["what"]), float(p["normal_ms"]), float(p["slow_ms"])) for p in found["parts"]]
        normal, slow = int(found["normal_frames"]), int(found["slow_frames"])
    except (KeyError, TypeError, ValueError): return None
    return normal, slow, sorted(parts, key=lambda p: p[3] - p[2] if slow else p[2], reverse=True)


def waits(r, most=12):
    """The table of what held the frames up, and the slowest frames in the order things happened."""
    found = held_up(r)
    if not found: return []
    normal, slow, parts = found
    shown = [p for p in parts if max(p[2:]) >= 0.1][:most]
    if not shown: return []
    width = max(len(f"{thread}: {what}") for thread, what, *_ in shown)
    lines = ["What a frame was held up by, in ms:", f"  {'':<{width}}  {'normal':>8}  {'slow':>8}", f"  {'frames':<{width}}  {normal:>8}  {slow:>8}"]
    lines += [f"  {f'{thread}: {what}':<{width}}  {a:>8.2f}  {b if slow else 0:>8.2f}" for thread, what, a, b in shown]
    for frame in r["held_up"].get("slowest", [])[:3]:
        steps = [p for p in sorted(frame["parts"], key=lambda p: -p[2])[:4] if p[2] >= 1]
        lines.append(f"At {length(frame['at_ms'] / 1000)}, {frame['ms']:.0f} ms: " + ", ".join(f"{t} {what} {ms:.0f}" for t, what, ms in steps))
        # A sample is about a millisecond of processor time.
        lines += [f"    about {n} ms in {t}: {where} {function[:90]}".rstrip() for t, where, function, n in frame.get("code", [])[:4] if n >= 5]
    return lines


def start(r, most=12):
    """What a profile that began with the app says about the time until its first picture."""
    try:
        found = r["held_up"]["start"]
        total, parts, ran = float(found["ms"]), {}, [(str(t), str(w), str(f), int(n)) for t, w, f, n in found["code"]]
        for thread, what, ms in found["parts"]: parts[f"{thread}: {what}"] = parts.get(f"{thread}: {what}", 0) + float(ms)
    except (KeyError, TypeError, ValueError): return []
    lines = [f"The first picture came after {total / 1000:.1f} s. What that waited for, in ms:"]
    lines += [f"  {ms:>7.0f}  {name}" for name, ms in sorted(parts.items(), key=lambda p: -p[1])[:most] if ms >= 1]
    # A sample is about a millisecond of processor time.
    if ran: lines += ["Code that ran until then, in about ms of processor time:"]
    return lines + [f"  {n:>7}  {t}: {where} {function[:80]}".rstrip() for t, where, function, n in ran[:most]]


def code(r):
    """Where the CPU time of a profile went: (frames' share of it, rows of (thread, where, function, percent, percent of slow
    frames)), or the reason there is none as text. None for a recording without it."""
    found = (r.get("held_up") or {}).get("cpu") if isinstance(r.get("held_up"), dict) else None
    try:
        if "unavailable" in found: return str(found["unavailable"])
        total, slow = int(found["samples"]), int(found["slow_samples"])
        if not total: return None
        return [(str(c["thread"]), str(c["where"]), str(c["function"]), 100 * c["samples"] / total, 100 * c["slow"] / slow if slow else 0.0) for c in found["code"]]
    except (KeyError, TypeError, ValueError): return None


def processor(r, most=15):
    """The tables of `code`: by library, then the busiest functions."""
    rows = code(r)
    if not rows: return []
    if isinstance(rows, str): return [f"Which code ran is not known: {rows}"]
    def table(title, entries):
        entries = [e for e in sorted(entries, key=lambda e: -e[1])[:most] if e[1] >= 0.5]
        width = max([len(name) for name, *_ in entries] + [len(title)])
        return [f"{title:<{width}}  {'all':>6}  {'slow':>6}"] + [f"  {name:<{width - 2}}  {a:>5.1f}%  {b:>5.1f}%" for name, a, b in entries]
    libraries, functions = {}, {}
    for thread, where, function, a, b in rows:
        for group, key in ((libraries, where), (functions, f"{thread}: {where}" + (f" {function[:80]}" if function else ""))):
            old = group.get(key, (0, 0)); group[key] = (old[0] + a, old[1] + b)
    cpu = r["held_up"]["cpu"]
    if "libraries" in cpu:     # the first profiles lack it, and their rows are only the 200 busiest
        libraries = {where: (100 * a / cpu["samples"], 100 * b / cpu["slow_samples"] if cpu["slow_samples"] else 0.0) for where, a, b in cpu["libraries"]}
    return table("Processor time by library", [(k, *v) for k, v in libraries.items()]) + table("Busiest functions", [(k, *v) for k, v in functions.items()])


def slow_because(r):
    """One sentence for a narrow page: what slow frames have most more of."""
    found = held_up(r)
    if not found or not found[1]: return []
    more = [(thread, what, b - a) for thread, what, a, b in found[2][:2] if b - a >= 0.5]
    return ["Slow frames took longer because of: " + ", ".join(f"{thread} {what} (+{extra:.1f} ms)" for thread, what, extra in more)] * bool(more)


def details(r):
    """Everything about one recording."""
    lines = [f"{r['app'] or 'App'}, {r['started']}, Bifrost {r['bifrost']}, {length(r['seconds'])} minutes, {len(r['frame_ms'])} frames"]
    for name, value, unit, digits, _ in FIGURES:
        figure = value(r)
        if figure is not None: lines.append(f"  {name}: {figure:.{digits}f} {unit}".rstrip())
    lines.append(f"  Frames over 25, 50 and 100 ms: {r['over_25']}, {r['over_50']}, {r['over_100']}")
    lines += ["  " + line for line in usage(r)]
    lines += [f"  {name.capitalize()}: {found}" for name, value in CONDITIONS if (found := value(r))]
    if r.get("pauses"): lines.append(f"  The window was out of sight {r['pauses']} time{'s' if r['pauses'] > 1 else ''}; that time isn't counted")
    lines += ["  " + line for line in start(r) + waits(r) + processor(r)]
    return lines + [f"  File: {r['file']}"]


def verdict(before, after, more_is_better):
    """What the two groups of figures allow to say."""
    if min(len(before), len(after)) < 2: return ""
    if {*before} == {*after} and len({*before}) == 1: return "same"
    if max(before) < min(after): return "better" if more_is_better else "worse"
    if max(after) < min(before): return "worse" if more_is_better else "better"
    return "too close to tell"


def compare(before, after):
    """Rows of (name, unit, digits, before, after, change in percent or None, verdict); each side is a list of figures."""
    rows = []
    for name, value, unit, digits, more_is_better in FIGURES:
        sides = [[figure for r in group if (figure := value(r)) is not None] for group in (before, after)]
        if not all(sides): continue
        old, new = (sum(side) / len(side) for side in sides)
        rows.append((name, unit, digits, *sides, 100 * (new / old - 1) if old else None, verdict(*sides, more_is_better)))
    return rows


def differences(before, after):
    """What besides Bifrost was not the same, one sentence each."""
    notes = []
    for name, value in CONDITIONS:
        sides = [sorted({str(value(r) or "unknown") for r in group}) for group in (before, after)]
        if sides[0] != sides[1] or len(sides[0]) > 1:
            notes.append(f"Not the same {name}: {' or '.join(sides[0])} against {' or '.join(sides[1])}")
    return notes


def comparison(before, after):
    """The text of `asgard benchmark APP --compare A B`."""
    def side(figures, digits):
        middle = f"{sum(figures) / len(figures):.{digits}f}"
        return middle + (f" ({min(figures):.{digits}f} to {max(figures):.{digits}f})" if len(figures) > 1 else "")
    def title(group):
        return f"Bifrost {' and '.join(sorted({r['bifrost'] for r in group}))}, {len(group)} run{'s' if len(group) > 1 else ''}"
    table = [("", title(before), title(after), "", "")]
    for name, unit, digits, old, new, change, word in compare(before, after):
        table.append((name + (f", {unit}" if unit else ""), side(old, digits), side(new, digits), "" if change is None else f"{change:+.1f}%", word))
    widths = [max(len(row[i]) for row in table) for i in range(5)]
    lines = ["  ".join(cell.ljust(width) for cell, width in zip(row, widths)).rstrip() for row in table]
    return "\n".join(lines + [""] + remarks(before, after)).rstrip()


def remarks(before, after):
    """What to know before believing a comparison."""
    notes = differences(before, after)
    if all(58.5 <= r["fps"] <= 60.5 for r in before + after):
        notes.append("Both ran at their 60 FPS limit, so the frame rate can't show what changed. The CPU times can.")
    if min(len(before), len(after)) < 2:
        notes.append("One run says little: no two runs of a game are alike. Record about three of the same route with each version.")
    return notes


# The same for the library, whose pages are narrow and set in a proportional font.
def versions(found):
    """The Bifrost versions recorded with, in the order they first appear."""
    return list(dict.fromkeys(r["bifrost"] for r in found if not r.get("profile")))


def title(r):
    return f"{r['started'][5:16]}   Bifrost {r['bifrost']}   {r['fps']:.1f} FPS" + ("   profile" if r.get("profile") else "")


def brief(r):
    """A recording in a few lines."""
    lines = [f"Average {r['fps']:.1f} FPS, 1% low {r['low_1']:.1f} FPS",
             f"Longest frame {r['longest_ms']:.1f} ms. Over 25 ms: {r['over_25']}, over 50 ms: {r['over_50']}, over 100 ms: {r['over_100']}"]
    if r.get("busiest_ms") is not None: lines.append(f"CPU a frame: {r['busiest_ms']:.2f} ms in {r['busiest_thread']}, the busiest thread")
    lines += slow_because(r) + usage(r)
    lines.append(f"{length(r['seconds'])} minutes, {len(r['frame_ms'])} frames, window {r['window'][0]} x {r['window'][1]}, {r['backend']}")
    if spoofed := r["launch"].get("device", {}).get("Spoofed as"): lines.append("Spoofed as: " + spoofed)
    return lines


def shareable(r):
    """A recording as text to paste elsewhere. Without the file's path, which holds the user's name."""
    lines = [f"{r['app'] or 'App'}, {r['started'][:16]}, Bifrost {r['bifrost']}", *brief(r)]
    if parts := [r[key] for key in ("cpu", "gpu") if r.get(key)]: lines.append("Computer: " + ", ".join(parts))
    return "\n".join(lines)


def brief_comparison(before, after):
    lines = [f"Runs: {len(before)} against {len(after)}"]
    for name, unit, digits, old, new, change, word in compare(before, after):
        extra = ", ".join(filter(None, ("" if change is None else f"{change:+.1f}%", word)))
        lines.append(f"{name}: {sum(old) / len(old):.{digits}f} to {sum(new) / len(new):.{digits}f} {unit}".rstrip() + (f" ({extra})" if extra else ""))
    notes = remarks(before, after)
    return lines + ([""] + notes if notes else [])
