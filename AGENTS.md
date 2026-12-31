# bifrost-emu

AArch64 Linux user-mode emulator for x86_64 Linux hosts: FrostJIT, reference
interpreter, Linux syscalls/VFS, dynamic linking, Android runtime and host
graphics/audio adapters.

## Where things are

- [Docs/Development/ARCHITECTURE.md](Docs/Development/ARCHITECTURE.md): how a program runs, how FrostJIT works, and which folder holds what. Start here.
  It states FrostJIT's tiers, stages, block limits, register roles, locks and cache sizes: a change to one of those updates it too.
- `External/frostjit/`: the CPU core (FrostJIT, interpreter, guest memory, `libfrostjit.a`), a git subtree of its own
  repository, `https://github.com/sloppyman2567/FrostJIT` (`main`), on the remote `frostjit`. It has its own build file
  (`frostjit.mk`, which the Makefile includes), docs and rules. Write paths inside it relative to that folder in its docs,
  and name Bifrost files as Bifrost's. From Bifrost's root, pull core changes with
  `git subtree pull --prefix=External/frostjit frostjit main` and push changes made here with
  `git subtree push --prefix=External/frostjit frostjit main`. Add the remote once with
  `git remote add frostjit https://github.com/sloppyman2567/FrostJIT.git`.
- [External/frostjit/Docs/JIT.md](External/frostjit/Docs/JIT.md): **read before any JIT, shared decoder or IR work.** Keep it short (how it works now). [Docs/Development/PROFILING.md](Docs/Development/PROFILING.md): profiler and trace switches.
- [Docs/Development/TESTS.md](Docs/Development/TESTS.md), [Docs/Development/ROOTFS.md](Docs/Development/ROOTFS.md), `Docs/Development/Android/`: tests, guest rootfs, Android runtime.
- [Docs/Players/INSTALL.md](Docs/Players/INSTALL.md): the plain install, update and remove steps for people; keep it in step with the README quick start
  and the site's Install page (`Tools/Site/install.html`).
- [Docs/Players/COMPATIBILITY.md](Docs/Players/COMPATIBILITY.md): the summary line and the table of every program that has been run.
- `Docs/archive/`: dated history, not required reading.
- `Source/` (headers beside sources), `Include/Bifrost/` (public headers), `Include/Generated/` (generated tables),
  `Guest/` (guest-side code), `Scripts/` and `Tools/` (setup, launcher, site).
- The version lives in `Include/Bifrost/Version.hpp`; keep README, Makefile, sample config, rootfs `os-release` and
  `Docs/Project/CHANGELOG.md` in step with it. The CPU core has its own version, `FROST_VERSION_*` in
  `External/frostjit/Include/FrostJIT/frost_cpu.h` (see `External/frostjit/AGENTS.md`): bump it too when the new Bifrost version changes the core's code, and name it in the changelog.

## Working rules

- If the local `.codex/memories/memory.md` index exists, consult it before working on a subsystem and give delegated reviewers the relevant entries. Keep local memory files out of Git.
- Start from the concrete failure, trace the first wrong value and compare with a trusted reference. Prefer primary
  sources. Say which claims were checked against a source and which were only observed in tests.
- Judge a change by the sites it reaches, not by the size of the file. Before calling something extendable rather than
  rewritten, grep every assumption the new contract breaks (a namespace bound, a variable range, a hard-coded slot
  mapping, an enum arm) and list the functions that encode the old contract; price the work by those sites, not by line
  counts or a first read. Say what survives unchanged and name what was checked.
- Keep correctness first: guest/host address boundaries, mapping and signal semantics, register widths and precise
  fault state. Never tailor runtime behaviour to one host, kernel or benchmark.
- Preserve uncommitted work, keep changes scoped and stay on the current branch. Commit related code and docs only;
  never push without explicit approval.
- Update the docs after the change. Guides describe how things work now; history goes to `Docs/archive/`.
- Sweep for stale text before committing (root rule): `git grep` every removed or renamed op, function, switch and file, read the
  comments around each edited declaration and emitter, and recheck the section in `External/frostjit/Docs/JIT.md`, `Docs/Project/roadmap.md`,
  `Docs/Project/CHANGELOG.md`, `Docs/archive/` and the nearest `AGENTS.md`. A new history section can make an older "not measured" or
  "next section" line wrong.
- Keep throwaway probes and logs outside the repository. Diagnostic switches belong in
  `External/frostjit/Source/System/Core/CoreDebugFlags.hpp` (anything the CPU core reads, `dbg()`) or `DebugFlags.hpp` (Bifrost only,
  `sys_dbg()`), not in repeated `getenv` calls.
- Name files after what they implement, never "misc", "common" or "core".
- A new script with a shebang needs `git update-index --chmod=+x PATH` (`core.fileMode` is false here).
- Rewriting a file can drop its executable bit on disk and git won't report it. Install steps (`install.sh`, the
  Makefile, `install-rootfs.sh`) run scripts as `bash` or `python3 PATH`; keep new steps that way.
- A build step's `stale` check in `android_provisioning.py` is also what stops `install-asgard.py --offline` and
  `--no-build`; give a new built part one, or those installs copy it out of date.
- Write pages for people (README, guides, roadmap, changelog, site) the way a person would say it: short plain sentences, contractions are
  fine, no slogans, no padding, no stacked clauses. Evidence, dates of checks and test counts go to `Docs/archive/`, commit messages and AGENTS.md.
- `Docs/Project/roadmap.md` is not a notebook: only things we plan to build, one short line each, and a line goes once it's done. Testing
  gaps ("try it on GNOME", "measure again"), measurements and known bugs go to the guide that owns them, the history or a GitHub issue.
- A change about speed measures the tables again that it makes out of date (`Docs/Development/PERFORMANCE.md` and the FrostJIT README), in the same way as before, and
  a table that was not measured again keeps its version and date.
- A changelog entry says what someone will notice. Fold small fixes to one part of the library into one entry, and leave out what
  nobody could notice.
- The README is a short page for people: what it is, quick start, a few screenshots and links. Long lists, tables and developer
  notes belong in `Docs/` (`COMPATIBILITY.md`, `PERFORMANCE.md`, `SCREENSHOTS.md`, `BUILDING.md`), not in the README.
- The project site is generated by `Tools/Site/build-site.py`: edit `Docs/Players/COMPATIBILITY.md`, `Docs/Development/PERFORMANCE.md`,
  `Docs/Players/SCREENSHOTS.md`, `compatibility.json` and `Tools/Site/*.html`, never the generated pages. Record a compatibility change
  in the `Docs/Players/COMPATIBILITY.md` row (the site shows it as the row's details), `compatibility.json` and the README's games count
  and badge; the site build fails if the table and `compatibility.json` disagree. The JIT page reads `Docs/Development/PERFORMANCE.md` (the
  CoreMark date and host sentence, the one-thread table with one Native and one QEMU row, the threads table and the `bench_*` table); keep their headers when re-measuring. The site's
  screenshots are the images listed in `Docs/Players/SCREENSHOTS.md`. `Tools/Site/asgard-library.png` is the real library window drawn
  offscreen at twice its size; redraw it when the desktop layout changes, and the build makes the page's and link previews' copies.
  A gameplay clip is an animated `.webp` in that list, with the TV of `Assets/Branding/gameplay-tv.svg` drawn around it for GitHub, and
  a 16:9 AV1 `.webm` of the same name beside it, which the site plays inside the drawing.
  The site, README and install guide offer the released AppImage first and building from source second.
- Setup scripts find host tools through `Scripts/Setup/find-host-tools.sh` and download through
  `download_progress.fetch`. The setup step list in `Scripts/Android/android_provisioning.py` stays in step with
  the Makefile's `android-provision` and `install-asgard.py`.
- In the desktop library an uncaught exception in a Qt slot aborts the process (PyQt6): catch it in the gamepad path, and
  end `QProcess` children before Qt destroys them. PyQt6 also drops a Python slot when a garbage collection frees it
  together with the wrapper of an object Qt made (an accepted socket the slot refers to): hold such objects until they finish.
- The installer AppImage (`Tools/AppImage/`, built by `build-appimage.sh`) bundles PySide6, never PyQt6, and builds its
  native parts in Ubuntu 24.04 (glibc 2.39), yet runs on glibc 2.38: the build fails if any file it carries imports a
  symbol newer than `GLIBC_2.38` or `GLIBCXX_3.4.32`, or if the emulator lacks the SDL3 window backend. Its native part
  runs in Docker or, with `APPIMAGE_DISTROBOX=NAME`, as the user in an Ubuntu 24.04 distrobox (`build-in-container.sh`
  takes `SRC`, `OUT` and `INPUT`, and installs packages only as root). It installs its Python, Java and image tools in
  `<prefix>/share/bifrost/runtime`, where the `asgard` wrapper and `android_paths.java()` find them; a new host program
  that provisioning or an app install runs must be bundled there too, or the AppImage install breaks on a bare system.
- What the AppImage carries brings its license along. In `build-in-container.sh`, copy a file of an Ubuntu package with `carry`, which
  collects the package's license and source link; for anything from elsewhere add the text and a line in `licenses/README.txt` in
  `build-appimage.sh`. The installer copies `licenses/` to `<prefix>/share/bifrost/licenses`. `make install` updates Bifrost's own
  texts and README lines there (`install-licenses`): a license change, or new third-party code built into the emulator, goes there too.
- Setup tells people only what it really does. A script names long work with `download_progress.announce` where that work
  starts, in a few plain words; the installer's window and the library's setup show it. An update that keeps its Android
  files lists no Android step, and one whose Asgard is the same (`asgard_stamp` in `BUILD.json` and the install record)
  leaves Asgard alone and says so. A build product in the payload that changes with every version breaks that stamp.
- The installer's window must work with a gamepad alone (it uses the payload's `android_gamepad.py`): a new button goes into
  `steer`'s rows, and a question goes through `ask`, never a window of its own.
- The Android image is unpacked once per setup, however many parts need it: pass `android_media.SystemImage` along, and
  never call `extract_system` for one part.
- Setup downloads the Android pack (`android_media.PACK_URL`), not the whole image. A new file taken from the image (`dump`,
  `rdump`) is not in the published pack: make a new one with `Tools/Android/android_pack.py`, raise `PACK_REVISION`, and publish
  it before the version that needs it. Never replace or delete a published pack: older versions pin it.
- Asgard's Qt code imports through `Scripts/Android/qt_binding.py` (`from qt_binding.QtCore import ...`), never `PyQt6` or
  `PySide6` directly: distributions package PyQt6, the AppImage bundles PySide6 (LGPL), and both must work. Run the
  library's offscreen tests under each binding after a Qt change.
- A session supervisor (`android_package.py run` as a program) moves into its own `app-asgard\x2d<package>-<session>.scope`
  (`android_sessions.enter_app_scope`) before it starts any child: start nothing ahead of that call, and never move out of a
  non-app unit, since `systemd-run` caps on test and game runs depend on staying in theirs.

## Build and validation

```sh
make -j8 USE_SDL2=1 USE_THUNK_GL=1 all lib
make setup-tests
make generated-check
make verify
bash Scripts/Testing/run_tests.sh --strict --filter 'NAMES'   # the tests for what changed, once
```

The runner does several tests at once. A new test that measures time, opens a window, or uses the GPU or the sound card belongs in its
`ALONE_TESTS`; any other must share no file name or port with the rest. Don't edit `run_tests.sh` in place while it runs: bash reads it
as it goes, so write a new file and rename it.

Before a release, or for a risky change (memory, signals, atomics), run the full suite in both modes:

```sh
bash Scripts/Testing/run_tests.sh --strict
bash Scripts/Testing/run_tests.sh --no-jit --strict
```

`make check-fresh` runs all of that, and the provisioning it needs, on a new machine (`Docs/Development/TESTS.md`).

Run emulator and test commands with GPU access. Headless builds (`USE_SDL2=0 USE_THUNK_GL=0`) have separate object
trees and are validated separately. Run the focused regressions for the changed contract, and report missing
optional fixtures and remaining limitations: a passing build or smoke launch does not establish game playability.

## Child DOX Index

- `External/frostjit/AGENTS.md` — the CPU core's rail: its layout, host contract and build; it indexes the FrostJIT,
  interpreter, guest memory and frost-run guides.
- `Source/System/AGENTS.md` — memory, loader, syscalls, VFS, Android and host integration; narrower guides live
  beside those subsystems.
