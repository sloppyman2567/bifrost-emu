"""Time played: what `asgard stats` shows.

A session records the seconds its app was in front (Session.update). Its folder goes after a week (prune_session_logs), so the
finished ones are added to a file per app, STATE/.playtime/PACKAGE.json, which outlives them, the app's data and the app.
"""
import json
import os
import time
import unicodedata
from pathlib import Path

FOLDER = ".playtime"
DAY = 24 * 60 * 60


def number(value):
    return type(value) in (int, float) and 0 <= value < 1e11


def ledger_path(app):
    return app.parent / FOLDER / (app.name + ".json")


def load(app):
    """The totals saved for an app; empty ones for a file that is missing or damaged."""
    empty = {"label": None, "sessions": 0, "seconds": 0, "longest": 0, "first": None, "last": None, "days": {}, "counted": []}
    try: saved = json.loads(ledger_path(app).read_text())
    except (OSError, ValueError): return empty
    if not isinstance(saved, dict): return empty
    total = {**empty, **{key: saved[key] for key in empty if key in saved}}
    if not (all(number(total[key]) for key in ("sessions", "seconds", "longest")) and isinstance(total["counted"], list)
            and all(total[key] is None or number(total[key]) for key in ("first", "last"))
            and isinstance(total["days"], dict) and all(map(number, total["days"].values()))): return empty
    return total


def played(record):
    """Seconds a session's app was in front. Sessions from before that was recorded count from start to end."""
    if number(record.get("played_seconds")): return record["played_seconds"]
    started, ended = record.get("started_at"), record.get("ended_at")
    return max(0, ended - started) if number(started) and number(ended) else 0


def records(app, counted=()):
    """{session ID: record} of the sessions whose folders are still there, without those already `counted`."""
    from android_sessions import DIR_NOFOLLOW, SESSION_ID, read_session_metadata
    found = {}
    try: names = sorted(os.listdir(app / "managed/sessions"))
    except OSError: return found
    for name in names:
        if name in counted or not SESSION_ID.fullmatch(name): continue
        try: folder = os.open(app / "managed/sessions" / name, DIR_NOFOLLOW)
        except OSError: continue
        try: record = read_session_metadata(folder)
        finally: os.close(folder)
        if isinstance(record, dict) and record.get("package") == app.name and number(record.get("started_at")): found[name] = record
    return found


def add(total, record):
    seconds, started = played(record), record["started_at"]
    if not seconds: return
    day = time.strftime("%Y-%m-%d", time.localtime(started))
    total["sessions"] += 1; total["seconds"] += seconds
    total["longest"] = max(total["longest"], seconds)
    total["first"] = min(total["first"] or started, started); total["last"] = max(total["last"] or started, started)
    total["days"][day] = total["days"].get(day, 0) + seconds


def summary(app, live=None):
    """An app's totals, with the sessions that are not in its file yet: one that runs now, or from an older version. `live`: what
    the session that runs says now (Session.snapshot); its record is up to a minute old."""
    total = load(app)
    for name, record in records(app, total["counted"]).items():
        add(total, live if live and live.get("played_at") and live.get("session_id") == name else record)
    return total


def collect(app, label=None):
    """Add the sessions to the app's file. The caller holds the app's lock, so none of them still runs. Never fails a launch."""
    from android_sessions import publish
    total, found = load(app), records(app)
    new = [name for name in found if name not in total["counted"]]
    if not new: return
    for name in new: add(total, found[name])
    total.update(counted=sorted(found), label=label or total["label"])      # what was pruned needs no mark
    try:
        ledger_path(app).parent.mkdir(exist_ok=True)
        publish(ledger_path(app), total)
    except OSError as error:
        print(f"Couldn't save the time played: {error}", flush=True)


def recent(total, days, now=None):
    """Seconds in the last `days` days, today included. A session counts for the day it began."""
    now = time.time() if now is None else now
    noon = time.mktime((*time.localtime(now)[:3], 12, 0, 0, 0, 0, -1))      # a day is not always 24 hours long
    wanted = {time.strftime("%Y-%m-%d", time.localtime(noon - DAY * back)) for back in range(days)}
    return sum(seconds for day, seconds in total["days"].items() if day in wanted)


def everything(state, apps):
    """Totals of every app that was played, the most played first. `apps`: installed_apps(); system apps are left out."""
    known = {app["package"]: app for app in apps}
    names = set(known) | {path.stem for path in (state / FOLDER).glob("*.json")}
    result = []
    for name in names:
        app = known.get(name)
        if app and app.get("system"): continue
        total = summary(state / name)
        if not total["sessions"]: continue
        del total["counted"]
        result.append(dict(total, package=name, label=(app or {}).get("label") or total["label"] or name, installed=app is not None))
    return sorted(result, key=lambda total: (-total["seconds"], total["package"]))


def exact(seconds):
    """With the seconds, for a time that counts on the screen."""
    hours, minutes, seconds = int(seconds) // 3600, int(seconds) // 60 % 60, int(seconds) % 60
    return (f"{hours} h " if hours else "") + (f"{minutes} min " if hours or minutes else "") + f"{seconds} s"


def span(seconds):
    minutes = int(seconds) // 60
    if not minutes: return "under 1 min" if seconds else "0 min"
    return f"{minutes} min" if minutes < 60 else f"{minutes // 60} h {minutes % 60} min"


def day(moment, now=None):
    now = time.time() if now is None else now
    date = time.localtime(moment)
    for back, word in ((0, "today"), (1, "yesterday")):
        if date[:3] == time.localtime(now - DAY * back)[:3]: return word
    return time.strftime("%b ", date) + str(date.tm_mday) + ("" if date.tm_year == time.localtime(now).tm_year else f", {date.tm_year}")


def counted(amount, word):
    return f"{amount} {word}" + ("" if amount == 1 else "s")


def width(text):
    """Columns in a terminal: a Japanese or Chinese character takes two."""
    return sum(0 if unicodedata.combining(c) else 2 if unicodedata.east_asian_width(c) in "WF" else 1 for c in text)


def table(totals, now=None):
    if not totals: return ["Nothing played yet."]
    lines = [f"{span(sum(t['seconds'] for t in totals))} played in {counted(len(totals), 'app')}, since {day(min(t['first'] for t in totals), now)}",
             f"Today: {span(sum(recent(t, 1, now) for t in totals))}. Last 7 days: {span(sum(recent(t, 7, now) for t in totals))}.", ""]
    rows = [(t["label"] + ("" if t["installed"] else " (not installed)"), span(t["seconds"]), counted(t["sessions"], "session"),
             "last played " + day(t["last"], now)) for t in totals]
    wide = [max(width(row[column]) for row in rows) for column in range(3)]
    return lines + [f"{name}{' ' * (wide[0] - width(name))}  {time_:>{wide[1]}}  {sessions:>{wide[2]}}  {last}" for name, time_, sessions, last in rows]


def details(total, now=None):
    return [total["label"], *(f"  {name + ':':<14} {value}" for name, value in (
        ("Time played", span(total["seconds"])), ("Today", span(recent(total, 1, now))), ("Last 7 days", span(recent(total, 7, now))),
        ("Last 30 days", span(recent(total, 30, now))), ("Sessions", total["sessions"]),
        ("Average", span(total["seconds"] / total["sessions"])), ("Longest", span(total["longest"])),
        ("First played", day(total["first"], now)), ("Last played", day(total["last"], now))))]
