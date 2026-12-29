#!/usr/bin/env python3
"""Build the project site (GitHub Pages: home, install, games, screenshots, changelog and JIT pages) from files in the repository.

The pages take the version from Include/Bifrost/Version.hpp, the summary and table of programs from
Docs/Players/COMPATIBILITY.md, the screenshots from Docs/Players/SCREENSHOTS.md and the CoreMark and bench_* tables from
Docs/Development/PERFORMANCE.md; the plain-language copy of each page is its own
file here (home.html, install.html, games.html, screenshots.html, changelog.html, jit.html) and layout.html holds the sidebar.
Each table row's status is checked against Scripts/Android/compatibility.json, and the build fails
rather than publish a page that disagrees with it. Writes one index.html per page, sitemap.xml
(submitted in Search Console: a project page's robots.txt is not read, only the domain root's) and
the screenshots (WebP; needs Pillow) to the output directory (default build/site), with the icon from
Assets/Branding (and the TV around gameplay clips), the library's picture (asgard-library.png) and the Search Console verification files
(google<token>.html, unchanged) kept beside this script.

Environment: SITE_URL (default from GITHUB_REPOSITORY, else the project's Pages address).
"""
import argparse
import datetime
import html
import json
import os
from pathlib import Path
import re
import shutil
import string
import subprocess

ROOT = Path(__file__).resolve().parents[2]
REPO = "https://github.com/sloppyman2567/bifrost-emu"
DESCRIPTION = ("Free, open-source emulator that runs Android games from an APK and ARM64 Linux apps on x86_64 Linux. "
               "JIT, Android 15 and your own GPU. Version {version}.")
LIBRARY_ALT = "The Asgard library with eight Android games, each marked Playable"


def site_url():
    if os.environ.get("SITE_URL"):
        return os.environ["SITE_URL"].rstrip("/") + "/"
    owner, _, name = os.environ.get("GITHUB_REPOSITORY", "sloppyman2567/bifrost-emu").partition("/")
    return f"https://{owner.lower()}.github.io/{name}/"


def inline(text):
    """README inline Markdown (code, bold, italics, links) as HTML; relative links point into the repository."""
    out, at = [], 0
    for match in re.finditer(r"`([^`]+)`|\*\*(.+?)\*\*|\*([^*]+)\*|\[([^\]]+)\]\(([^)]+)\)", text):
        out.append(html.escape(text[at:match.start()], quote=False))
        code, bold, italic, label, target = match.groups()
        if code is not None:
            out.append(f"<code>{html.escape(code, quote=False)}</code>")
        elif bold is not None:
            out.append(f"<strong>{inline(bold)}</strong>")
        elif italic is not None:
            out.append(f"<em>{inline(italic)}</em>")
        else:
            if target.startswith("#"):
                target = REPO + target
            elif not re.match(r"[a-z]+://", target):
                target = f"{REPO}/blob/main/{target}"
            out.append(f'<a href="{html.escape(target)}">{inline(label)}</a>')
        at = match.end()
    out.append(html.escape(text[at:], quote=False))
    return "".join(out)


def plain(text):
    return re.sub(r"\[([^\]]+)\]\([^)]+\)", r"\1", text).replace("**", "").replace("`", "")


def normalized(name):
    name = re.sub(r"\(.*?\)", "", name.lower())
    return " ".join(re.sub(r"[^a-z0-9 ]+", " ", name).split())


def status_of(text):
    """The row's status class: playable, works (an app that isn't a game), flaky, blocked, tested (test suites) or starts."""
    lowered = text.lower()
    if lowered.startswith("blocked"):
        return "blocked"
    if lowered.startswith("works"):
        return "works"
    if lowered.startswith("flaky"):  # played once, but not counted: the row may still say maintainer-confirmed further on
        return "flaky"
    if re.search(r"maintainer-(confirmed|reported)( stable)? (gameplay|playable|play|cooking|extended)", lowered):
        return "playable"
    if lowered.startswith(("covered by", "crc-validated")):
        return "tested"
    return "starts"


def readable(date):
    """An ISO date the way the changelog page writes it: Dec 21, 2026."""
    day = datetime.date.fromisoformat(date)
    return f"{day:%b} {day.day}, {day.year}"


LABELS = {"playable": "Playable", "works": "Works", "flaky": "Flaky", "blocked": "Blocked", "tested": "Tested", "starts": "Starts"}


TABLE = re.compile(r"^\| Program \| Kind \| Status \|\n\|[-|]+\|\n((?:\|.*\|\n)+)", re.M)


def table_rows(text, where):
    table = TABLE.search(text)
    if not table:
        raise SystemExit(f"{where} 'What runs' table not found")
    return [tuple(cell.strip() for cell in line.strip("|").split(" | ")) for line in table.group(1).splitlines()]


def games(compat):
    source = ROOT / "Docs/Players/COMPATIBILITY.md"
    page = source.read_text()
    summary = re.search(r"\*\*(\d+) Android games recorded \((\d{4}-\d{2}-\d{2})\): (\d+) playable\*\*.*?(?=\n\n)", page, re.S)
    if not summary:
        raise SystemExit("Docs/Players/COMPATIBILITY.md summary line not understood")
    full = table_rows(page, "Docs/Players/COMPATIBILITY.md")
    rows, statuses, playable = [], [], []
    # The rendered rows use repository-relative paths, not paths relative to the source page.
    def from_root(cell):
        def repo_link(match):
            target = (source.parent / match[1]).resolve().relative_to(ROOT)
            return f"]({target.as_posix()}"
        return re.sub(r"\]\((?![a-z][a-z0-9+.-]*:|/|#|Docs/)([^\s)]+)", repo_link, cell)

    def add_row(name, platform, state, metadata, result):
        rows.append(f'      <tr data-status="{state}" data-platform="{platform}">'
                    f'<td class="name"><span class="title">{name}</span><small>{metadata}</small></td>'
                    f'<td><span class="pill {state}">{LABELS[state]}</span></td>'
                    f'<td class="note">{result}</td></tr>')

    for program, kind, status in full:
        program, kind, status = from_root(program), from_root(kind), from_root(status)
        state = status_of(status)
        statuses.append((normalized(plain(program)), state))
        if state == "playable":  # names for the home page, without versions
            playable += [re.sub(r"\s+\d+(\.\d+)+$", "", name.strip()) for name in plain(program).split(", ")]
        if not kind.startswith("Android"):
            result = re.sub(r"^Maintainer-(confirmed|reported) ", "", status)
            add_row(inline(program), "Linux", state, inline(kind), inline(result[:1].upper() + result[1:]))

    # Launcher records distinguish editions and individual games grouped in the guide.
    # Use their actual observations once, rather than repeating the guide's account.
    # Playable ones come first, then by name; the Linux programs keep the guide's order.
    linux_rows = rows
    rows = []
    order = ("playable", "works", "flaky", "starts", "blocked")
    for app in sorted(compat["apps"].values(), key=lambda app: (order.index(app["status"]) if app["status"] in order else len(order),
                                                                app["name"].casefold())):
        name = html.escape(app["name"])
        if app.get("page"):
            name = f'<a href="{REPO}/blob/main/{html.escape(app["page"])}">{name}</a>'
        version = f' · v{html.escape(app["tested_version"])}' if app.get("tested_version") else ""
        metadata = f'Android{version} · {readable(app["checked"])}'
        result = html.escape(app["evidence"])
        for note in app.get("notes", []):
            result += f'<p class="small">{html.escape(note)}</p>'
        state = app["status"] if app["status"] in LABELS else "starts"
        add_row(name, "Android", state, metadata, result)
    rows.extend(linux_rows)
    # Every playable, working, flaky or blocked app on record has a row, and the row agrees with it.
    for package, app in compat["apps"].items():
        if app["status"] not in ("playable", "works", "flaky", "blocked"):
            continue
        name = normalized(app["name"])
        found = [state for row, state in statuses if name in row]
        if not found:
            raise SystemExit(f"Docs/Players/COMPATIBILITY.md has no row for {app['name']} ({package}, {app['status']})")
        if app["status"] == "playable" and "playable" not in found:
            raise SystemExit(f"Docs/Players/COMPATIBILITY.md marks {app['name']} {found[0]}, compatibility.json playable")
        if app["status"] == "works" and "works" not in found:
            raise SystemExit(f"Docs/Players/COMPATIBILITY.md marks {app['name']} {found[0]}, compatibility.json works")
        if app["status"] == "flaky" and "flaky" not in found:
            raise SystemExit(f"Docs/Players/COMPATIBILITY.md marks {app['name']} {found[0]}, compatibility.json flaky")
        if app["status"] == "blocked" and found[0] not in ("blocked", "playable"):
            raise SystemExit(f"Docs/Players/COMPATIBILITY.md marks {app['name']} {found[0]}, compatibility.json blocked")
    text = " ".join(summary.group(0).split()).replace(summary.group(2), readable(summary.group(2)), 1)
    return summary, inline(text), "\n".join(rows), playable


def performance():
    """The CoreMark (one and several threads) and bench_* tables of Docs/Development/PERFORMANCE.md for the JIT page; the build fails rather than show figures it misread."""
    body = (ROOT / "Docs/Development/PERFORMANCE.md").read_text()
    when = re.search(r"CoreMark \(([A-Z][a-z]+ \d{1,2}, \d{4})\), measured on (an? [^,]+?) with", body)
    def table(header):
        match = re.search(rf"^{re.escape(header)}\n\|[-|]+\|\n((?:\|.*\|\n)+)", body, re.M)
        return [[cell.strip() for cell in line.strip("|").split(" | ")] for line in match.group(1).splitlines()] if match else []
    coremark = table("| Build | Median iterations/s |")
    threads = table("| Threads | Native | bifrost-emu | QEMU | bifrost-emu / native |")
    bench = table("| Benchmark | Interpreter | JIT | Speedup |")
    if not when or len(coremark) < 3 or not threads or not bench or not all(re.fullmatch(r"[\d,]+", value) for _, value in coremark):
        raise SystemExit("Docs/Development/PERFORMANCE.md CoreMark or bench_* table not understood")
    values = [int(value.replace(",", "")) for _, value in coremark]
    def only(word):
        found = [value for (build, _), value in zip(coremark, values) if word in build]
        if len(found) != 1:
            raise SystemExit(f"Docs/Development/PERFORMANCE.md CoreMark table needs exactly one {word} row")
        return found[0]
    qemu, native = only("QEMU"), only("Native")
    reference = lambda build: "QEMU" in build or "Native" in build
    # The first row that is no reference is the current build.
    current = next(value for (build, _), value in zip(coremark, values) if not reference(build))
    top = max(values)
    # One series: Bifrost builds in the accent, the references in neutral gray; every value is printed.
    rows = "\n".join(
        f'        <tr class="{"ref" if reference(build) else ""}"><th scope="row">{inline(build)}</th><td><span class="track">'
        f'<span class="bar" style="width: {value / top * 100:.1f}%"></span></span><span class="value">{shown}</span></td></tr>'
        for (build, shown), value in zip(coremark, values))
    bench_rows = "\n".join("      <tr>" + "".join(f"<td>{inline(cell)}</td>" for cell in row) + "</tr>" for row in bench)
    thread_rows = "\n".join("      <tr>" + "".join(f"<td>{inline(cell)}</td>" for cell in row) + "</tr>" for row in threads)
    return {"host": html.escape(when.group(2)), "measured": html.escape(when.group(1)), "vs_qemu": f"{current / qemu:.1f}",
            "vs_native": f"{100 * current / native:.0f}", "coremark_rows": rows, "thread_rows": thread_rows, "bench_rows": bench_rows}


def television(source, name, alt, caption, images, url):
    """A gameplay clip playing inside the outline TV of Assets/Branding: the .webm beside the clip's animated picture. The drawing is
    part of the page, so its lines follow the text color. Until the clip plays (or if the browser can't play it) a still from it shows."""
    from PIL import Image
    drawing = (ROOT / "Assets/Branding/gameplay-tv.svg").read_text()
    width, height = map(int, re.search(r'viewBox="0 0 (\d+) (\d+)"', drawing).groups())
    x, y, w, h = map(int, re.search(r'data-screen="(\d+) (\d+) (\d+) (\d+)"', drawing).groups())
    drawing = re.sub(r"\s*<!--.*?-->", "", drawing.strip(), flags=re.S).replace("<svg ", '<svg aria-hidden="true" ', 1)
    shutil.copyfile(source.with_suffix(".webm"), images / f"{name}.webm")
    with Image.open(source) as image:       # the picture has the TV drawn around the clip: keep the screen, inside its round corners
        image.seek(image.n_frames * 2 // 5)      # past the start, which may be a dull moment
        scale = image.width / width
        screen = image.convert("RGB").crop([round(v * scale) for v in (x + 2, y + 2, x + w - 2, y + h - 2)])
        screen.save(images / f"{name}-still.webp", quality=85, method=6)
    place = f"left: {100 * x / width:.3f}%; top: {100 * y / height:.3f}%; width: {100 * w / width:.3f}%; height: {100 * h / height:.3f}%"
    return (f'    <figure class="wide tv"><div>{drawing}<video style="{place}" src="{url}images/{name}.webm" '
            f'poster="{url}images/{name}-still.webp" aria-label="{html.escape(alt)}" muted loop playsinline preload="none"></video></div>'
            f'<figcaption><span>{html.escape(caption)}</span><button type="button" hidden>Pause</button></figcaption></figure>')


def screenshots(output, url):
    """The screenshots of Docs/Players/SCREENSHOTS.md as WebP at most 960 px wide (twice their width on the page), each linking to its
    image, since the tile crops it. An animated one is a gameplay clip, shown in a TV. Also the home page's figure for the first clip."""
    try:
        from PIL import Image
    except ImportError:
        raise SystemExit("build-site.py needs Pillow (python3 -m pip install pillow)")
    shots, clip = [], ""
    images = output / "images"
    images.mkdir(parents=True, exist_ok=True)
    catalog = ROOT / "Docs/Players/SCREENSHOTS.md"
    for src, alt, caption in re.findall(r'<img src="([^"]+)" alt="([^"]+)"[^>]*><br><sub>([^<]+)</sub>',
                                        catalog.read_text()):
        source = catalog.parent / src
        stem = source.parent.name.lower() + "-" + source.stem
        with Image.open(source) as image:
            if getattr(image, "is_animated", False):
                shots.append(television(source, stem, alt, caption, images, url))
                clip = clip or shots[-1]
                continue
            image = image.convert("RGB")
            image.thumbnail((960, 960))
            image.save(images / f"{stem}.webp", quality=80, method=6)
            width, height = image.size
        shots.append(f'    <figure><a href="{url}images/{stem}.webp"><img src="{url}images/{stem}.webp" alt="{html.escape(alt)} running on '
                     f'bifrost-emu" width="{width}" height="{height}" loading="lazy" decoding="async"></a>'
                     f'<figcaption>{html.escape(caption)}</figcaption></figure>')
    if not shots:
        raise SystemExit("Docs/Players/SCREENSHOTS.md has no screenshots")
    return "\n".join(shots), clip


def library_picture(images):
    """The library's picture for the home page (WebP, with its size) and for link previews (PNG: not every site shows WebP there)."""
    from PIL import Image
    with Image.open(Path(__file__).with_name("asgard-library.png")) as image:
        image = image.convert("RGB")
        image.save(images / "asgard-library.webp", quality=85, method=6)
        preview = image.resize((1200, round(image.height * 1200 / image.width)), Image.LANCZOS)
        preview.save(images / "asgard-library.png", optimize=True)
        return image.size, preview.size


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--output", type=Path, default=ROOT / "build/site")
    args = parser.parse_args()
    compat = json.loads((ROOT / "Scripts/Android/compatibility.json").read_text())
    version = re.search(r'VERSION\s*=\s*"([^"]+)"', (ROOT / "Include/Bifrost/Version.hpp").read_text()).group(1)
    description = DESCRIPTION.format(version=version)
    url = site_url()
    if args.output.exists():
        shutil.rmtree(args.output)
    args.output.mkdir(parents=True)
    summary, summary_html, rows, playable = games(compat)
    shots, gameplay = screenshots(args.output, url)
    library, og = library_picture(args.output / "images")
    preview = url + "images/asgard-library.png"
    branding = ROOT / "Assets/Branding"
    shutil.copyfile(branding / "bifrost-emu-icon.svg", args.output / "icon.svg")
    icon = re.sub(r"<title>.*?</title>\s*", "", (branding / "bifrost-emu-icon.svg").read_text().strip())
    icon = icon.replace("<svg ", '<svg aria-hidden="true" ', 1)
    site = {"@type": "WebSite", "@id": url + "#website", "name": "bifrost-emu", "alternateName": "Bifrost", "url": url,
            "inLanguage": "en"}
    json_ld = {"@context": "https://schema.org", "@graph": [site, {
        "@type": "SoftwareApplication", "@id": url + "#software", "name": "bifrost-emu",
        "alternateName": "Bifrost", "applicationCategory": "UtilitiesApplication", "applicationSubCategory": "Emulator",
        "operatingSystem": "Linux (x86_64)", "softwareRequirements": "x86_64 Linux with SSE4.1 and FMA3",
        "softwareVersion": version, "description": description, "url": url, "downloadUrl": REPO + "/releases/latest",
        "installUrl": url + "install/", "codeRepository": REPO, "license": "https://spdx.org/licenses/0BSD.html",
        "isAccessibleForFree": True, "image": preview,
        "featureList": ["Run Android games and apps from an APK on Linux", "Run ARM64 (AArch64) Linux programs on x86_64",
                        "JIT compiler from ARM64 to x86_64", "OpenGL and Vulkan on the host GPU",
                        "Gamepad, keyboard and mouse input, with a gamepad touch cursor for touch-only apps"],
        "offers": {"@type": "Offer", "price": "0", "priceCurrency": "USD"},
    }]}
    def page_ld(kind, name, path, description):
        """A sub-page's structured data: the page and its place under the home page."""
        return {"@context": "https://schema.org", "@graph": [
            {"@type": kind, "@id": url + path + "#page", "name": name, "description": description, "url": url + path,
             "isPartOf": {"@id": url + "#website"}, "inLanguage": "en"},
            {"@type": "BreadcrumbList", "itemListElement": [
                {"@type": "ListItem", "position": 1, "name": "bifrost-emu", "item": url},
                {"@type": "ListItem", "position": 2, "name": name, "item": url + path}]}]}
    panel = ('<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="1.8" stroke-linecap="round" '
             'stroke-linejoin="round" aria-hidden="true"><rect x="3" y="4" width="18" height="16" rx="2.5"/>'
             '<path d="M9.5 4v16"/></svg>')
    pages = (("", "Home"), ("install/", "Install"), ("games/", "Games"), ("screenshots/", "Screenshots"),
             ("changelog/", "Changelog"))
    technical = (("jit/", "How it works"),)  # in the sidebar beside the project links, not among the pages a player looks for

    def render(name, title, path, description, structured, **values):
        def links(entries):
            return "".join(f'<a href="{url}{target}"{" aria-current=\"page\"" if target == path else ""}>{label}</a>'
                           for target, label in entries)
        main = string.Template(Path(__file__).with_name(name).read_text()).substitute(url=url, repo=REPO, **values)
        page = string.Template(Path(__file__).with_name("layout.html").read_text()).substitute(
            title=html.escape(title), description=html.escape(description), canonical=url + path, url=url, repo=REPO,
            og_image=preview, og_width=og[0], og_height=og[1], og_alt=LIBRARY_ALT, icon=icon, nav=links(pages[:3]), more=links(pages[3:] + technical), panel=panel,
            json_ld=json.dumps(structured, separators=(",", ":")).replace("</", "<\\/"), version=html.escape(version), main=main)
        target = args.output / path / "index.html"
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_text(page)
    names = "\n".join(f"    <li>{html.escape(name)}</li>" for name in playable)
    render("home.html", "Run Android Games and ARM64 Apps on Linux | bifrost-emu", "", description, json_ld,
           version=html.escape(version), games=summary.group(1), playable=summary.group(3), summary=summary_html,
           playable_names=names, gameplay=gameplay, library_width=library[0], library_height=library[1], library_alt=LIBRARY_ALT)
    install_description = ("Install bifrost-emu on Linux with the AppImage installer or from source, add an Android APK and play. "
                           "Also covers Debian, Ubuntu and Bazzite.")
    render("install.html", "Install bifrost-emu: Android APK Emulator for Linux", "install/", install_description,
           page_ld("WebPage", "Install bifrost-emu", "install/", install_description))
    releases = re.findall(r'<details class="release" id="v([\d-]+)"( open)?>', Path(__file__).with_name("changelog.html").read_text())
    if not releases or not releases[0][1] or any(is_open for _, is_open in releases[1:]):
        raise SystemExit("Tools/Site/changelog.html: the newest release, and only that one, has to be open")
    if releases[0][0].replace("-", ".") != version:
        raise SystemExit(f"Tools/Site/changelog.html has no release notes for {version}")
    changelog_description = "What changed in bifrost-emu: short release notes for Asgard, FrostJIT, and ARM64 Linux apps."
    render("changelog.html", "Bifrost Release Notes | bifrost-emu", "changelog/", changelog_description,
           page_ld("CollectionPage", "bifrost-emu release notes", "changelog/", changelog_description))
    shots_description = ("Screenshots of Android games and Linux apps running on bifrost-emu, an ARM64 emulator for "
                         "x86_64 Linux, captured from real sessions.")
    render("screenshots.html", "bifrost-emu Screenshots: Android Games on Linux", "screenshots/", shots_description,
           page_ld("CollectionPage", "bifrost-emu screenshots", "screenshots/", shots_description), shots=shots)
    jit_description = ("How FrostJIT, the bifrost-emu compiler, turns ARM64 Android and Linux code into native x86_64 code, "
                       "how fast it runs against QEMU and how it stays correct.")
    render("jit.html", "FrostJIT: How bifrost-emu Runs ARM64 Code on x86_64", "jit/", jit_description,
           page_ld("TechArticle", "FrostJIT, the bifrost-emu JIT compiler", "jit/", jit_description), **performance())
    # As many playable names as fit the ~160 characters a search result shows.
    lead = (f"Android games that run on Linux with bifrost-emu: {summary.group(3)} of {summary.group(1)} playable, "
            f"including ")
    def joined(names):
        return names[0] if len(names) == 1 else ", ".join(names[:-1]) + " and " + names[-1]
    listed = playable[:1]
    while len(listed) < len(playable) and len(lead + joined(playable[:len(listed) + 1])) < 159:
        listed = playable[:len(listed) + 1]
    games_description = lead + joined(listed) + "."
    render("games.html", "Android Games That Run on Linux: bifrost-emu List", "games/", games_description,
           page_ld("CollectionPage", "bifrost-emu game compatibility", "games/", games_description),
           games=summary.group(1), playable=summary.group(3), checked=readable(summary.group(2)), rows=rows)
    # Search Console's HTML-file verification: served as downloaded, next to the page.
    for verification in sorted(Path(__file__).parent.glob("google*.html")):
        if not re.fullmatch(r"google[0-9a-f]{16}\.html", verification.name) or \
                verification.read_text().strip() != f"google-site-verification: {verification.name}":
            raise SystemExit(f"{verification.name} is not a Search Console verification file")
        shutil.copyfile(verification, args.output / verification.name)
    # The date of the newest commit to anything the pages are built from (the build date when git is unavailable).
    try:
        today = subprocess.run(["git", "log", "-1", "--format=%cs", "--", "README.md", "Docs/Players/COMPATIBILITY.md", "Docs/Development/PERFORMANCE.md",
                                "Docs/Players/SCREENSHOTS.md", "Scripts/Android/compatibility.json",
                                "Include/Bifrost/Version.hpp", "Docs/Images", "Assets/Branding", "Tools/Site"],
                               cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()
        datetime.date.fromisoformat(today)
    except (OSError, ValueError, subprocess.CalledProcessError):
        today = datetime.date.today().isoformat()
    (args.output / "sitemap.xml").write_text(
        '<?xml version="1.0" encoding="UTF-8"?>\n<urlset xmlns="http://www.sitemaps.org/schemas/sitemap/0.9">\n'
        + "".join(f"  <url><loc>{url}{path}</loc><lastmod>{today}</lastmod></url>\n" for path, _ in pages + technical)
        + "</urlset>\n")
    print(f"Wrote {args.output.relative_to(ROOT) if args.output.is_relative_to(ROOT) else args.output} for {url}")


if __name__ == "__main__":
    main()
