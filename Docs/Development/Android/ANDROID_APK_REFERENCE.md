# Asgard developer reference

To install or play a game, use the [APK guide](../../Players/ANDROID_APK.md).

[Setup](#setup-and-use) · [Commands](#the-asgard-command) · [Settings](#per-app-settings) · [Desktop library](#desktop-library) · [Package internals](#package-and-runtime-ownership) · [Tests](#verification)

## Host file limits

The emulator executable raises its own host `RLIMIT_NOFILE` soft limit to
the inherited hard limit before startup, including its Binder-broker mode.
Desktop sessions commonly supply 1024 soft / 1048576 hard; large managed
apps therefore no longer need a preceding `ulimit -n 1048576`. This uses
the permitted ceiling rather than assuming a particular distribution's
limit. It leaves the hard limit and parent desktop/shell unchanged. A
lower hard limit still constrains open files; a failed adjustment prints
one warning and startup continues under the inherited limit. This is a
host-executable startup policy, not complete guest resource-limit emulation
or a change to resource limits of library-embedding callers.

## Launch paths

Bifrost installs signed APK sets and executes an
`android.app.NativeActivity` through the real guest Bionic linker, and managed
SurfaceView Activities through the ART/framework
[managed launcher](ANDROID_RUNTIME_REFERENCE.md#managed-apk-launcher-2026-10-08).
The regression APK uses split assets, pthread/TLS, persistent storage, EGL
pixel readback and an actual Binder service call. Managed Activities still
require guest ART and Android framework startup.

## Setup and use

On Debian and Ubuntu the `bifrost-emu-asgard` package does all of the provisioning below: install it and run `asgard-setup`
(see [Debian and Ubuntu packages](../../Players/INSTALL.md#debian-and-ubuntu-packages)). It prints a numbered heading for each of its nine steps, and every download shows its progress:
on a terminal one line updates in place (`Android 15 system image  [=====>   ]  33%  8.0 MiB/24.0 MiB  6.4 MiB/s  ETA 0:02`),
and piped into a log it prints a line per ten percent. An interrupted download (Ctrl-C, a lost connection, a crash)
is kept as `NAME.part` beside its destination, and the next run resumes it with an HTTP range request, or starts that file
again where the server cannot resume; a finished file replaces the destination only after its SHA-256 matches, and a
resumed file that fails the check is downloaded once more from the start. Android's files come from our GitHub in one pack
([how it is made](#the-android-pack)). When that fails, setup takes the whole LineageOS image, in parallel ranges from
the SourceForge mirrors that answer a short probe fastest, and one measured far slower than the fastest gets no part of it,
so a throttled mirror cannot hold up the end of the download. The download stays in `~/.cache/bifrost/android-media` for the
installer AppImage (`build/android-media-source` in a checkout), so a later setup reuses it instead of fetching it
again. The rest of this section is the route from a source checkout.

Provision Python 3.12 or newer, Clang/LLD, `debugfs` from e2fsprogs and a JDK containing
`java` and `keytool`. Building the managed launcher also needs `javac`, found through `JAVAC`, `PATH`,
`JAVA_HOME`, then the newest JDK under `/usr/lib/jvm`, `/usr/lib64/jvm` or `/usr/java`. The signing and manifest tools are checksum-pinned AOSP
downloads; no full Android SDK installation is required. `make deps` (`Scripts/Setup/install-deps.sh`) installs all of
these with apt, dnf, zypper or pacman, and asks for `sudo` only if something is missing. It keeps a JDK you already have, and
counts a tool or a `pkg-config` library as present wherever it is. `make android-provision` finds these tools without root
too (`Scripts/Setup/find-host-tools.sh`): `debugfs` in `/usr/sbin`, `javac` and `keytool` under `/usr/lib/jvm`, versioned
`clang-N`, `~/.local/bin`, `/opt`, Nix, Homebrew, conda, SDKMAN and `BIFROST_TOOL_DIRS`. A tool found off `PATH` is linked into
`build/host-bin`, which the Makefile appends to `PATH`, so a tool on `PATH` is never shadowed; what is missing is named with the
package that provides it. Without an SDL3 package, `make bootstrap` builds SDL 3.4.18 into `Tools/sdl3`
(`Tools/Fetch/fetch-sdl3.py`, pinned SHA-256, CMake) and refuses a build that has neither X11 nor Wayland; the emulator
loads it from `PREFIX/lib/bifrost` or the checkout's `Tools/sdl3/lib` when the system has no `libSDL3.so.0`. Python
comes from the distribution and `make deps` does not check its version: Debian 12's 3.11, for one, is too old. Not every
distribution has been shown to work; see the [support matrix](../../Players/SUPPORT.md).

From a fresh clone, one target does all of the provisioning and the install, with about 550 MB of pinned downloads:

```bash
make provision-asgard PREFIX=$HOME/.local       # for your user, no root needed
asgard --help                                   # with ~/.local/bin on PATH

sudo make install-asgard                        # or system-wide: builds what is needed, then installs under $(PREFIX), default /usr/local
make android-provision                          # the building alone, as your user (nothing is installed)
```

`PREFIX` and `DESTDIR` work as for `make install`. The default `PREFIX`, `/usr/local`, needs root, so `make
provision-asgard` checks first that it can write there and fails before downloading anything. Running it again is always
safe: each step keeps what it already verified, and the install copies only what differs.

- `sudo make install-asgard` builds whatever is missing or out of date first (as the checkout's owner, so root downloads
  nothing and owns no build files), then installs. `Scripts/Setup/install-asgard.py --no-build` skips the building and stops
  at what is missing.
- It does not build `bifrost-emu` (`make`, then `sudo make install`) and does not install host packages (`make deps`,
  which also installs PyQt6; `asgard launcher` needs PyQt6 or PySide6, nothing else does).
- `make bootstrap` runs `make deps`, builds and installs the emulator, then runs this target, under `~/.local` unless you give a
  `PREFIX`. It has not yet been confirmed end to end.

Two installs, for example `/usr/local` and `~/.local`, are separate copies: whichever `bin` comes first on `PATH` runs, and
`bifrost-emu` uses the Asgard beside it. Installed copies share app data only if they select the same library
(see [package and runtime ownership](#package-and-runtime-ownership)). To update an install, use its own prefix;
the steps are in [Install and update](../../Players/INSTALL.md).

**Check for updates** in the library checks published GitHub releases, not checkout commits. The library that `asgard` opens also looks every two hours
(`watch_updates`, off with `updates/automatic=false` in its settings) and only says that a newer release is out.
It can download a checksum-verified installer for a recognized per-user AppImage installation. Opening that installer
is a separate action, checked again against the current installation and blocked while app sessions or conflicting work
are active. System, package-managed and source installs get instructions instead; the library does not invoke Git or sudo
to update itself. Neither this check nor the installer is the APK update path.

Asgard remembers which `bifrost-emu` build it was installed for and prints one warning if it is started with another one.
Update both to clear it. The warning never blocks anything, and `BIFROST_NO_PAIRING_WARNING=1` silences it.

When an update makes the Android framework or runtime image unusable, the install deletes and rebuilds it by itself
(`--replace-obsolete`; it downloads Android's files again, about 350 MB, unless they are still in the cache). It only ever does that to a tree whose own manifest says
it cannot be used.

`make android-provision` runs these steps, which can also be run by hand (each keeps what is already current):

```bash
python3 Tools/Android/fetch-android-runtime.py
python3 Tools/Android/fetch-aapt2.py
python3 Tools/Android/fetch-android-package-tools.py
python3 Tools/Android/build-android-adapters.py
python3 Scripts/Android/android_managed.py build
python3 Tools/Android/android_framework.py --replace-obsolete
python3 Tools/Android/android_art.py --replace-obsolete
python3 Tools/Android/android_microg.py
```

With the emulator built (`make -j6 USE_SDL2=1 USE_SDL3=1 USE_THUNK_GL=1`), install and run an app from the checkout:

```bash
make android-window-plugin                      # only for --android-window-plugin below
python3 Scripts/Android/android_package.py install /path/to/package.apkm
python3 Scripts/Android/android_package.py run org.example.package

# Diagnose native loading even when the package has a managed launcher.
# Each library gets a fresh process; constructors run, JNI_OnLoad does not.
python3 Scripts/Android/android_package.py probe org.example.package
python3 Scripts/Android/android_package.py probe org.example.package --library libunity.so

# Use the loadable SDL3 window backend instead of the built-in backend.
python3 Scripts/Android/android_package.py run org.example.package \
    --android-window-plugin build/release-sdl1-gl1/plugins/android-window-sdl.so
```

`bifrost-emu PATH.apk` does the same without naming Asgard: a file ending in `.apk`,
`.apkm`, `.apks` or `.xapk` replaces the process with `python3 asgard.py --emu
<this binary> run PATH [args]` (so exit status and signals pass through), taking
`-d`/`--allow-downgrade` and `--android-window-plugin PATH` along. It uses the first
`Scripts/Android/asgard.py` it finds in: `$BIFROST_ASGARD`; next to the executable
(a source checkout); `<executable dir>/../share/bifrost/asgard`; `$XDG_DATA_HOME/bifrost/asgard`
(default `~/.local/share/bifrost/asgard`); `/usr/local/share/bifrost/asgard`;
`/usr/share/bifrost/asgard`. If none exists it lists them and names the installer
(status 127; 126 for a file that is not a ZIP). `BIFROST_ROOT` is removed
from the environment first, because it would confine every Android process.

### The `asgard` command

Installed, the command is `asgard`; from a checkout it is `python3 Scripts/Android/asgard.py`. `asgard COMMAND --help` lists one
command's options, and a package name, part of one, or an app's title is enough wherever a command takes an app.

| Command | What it does |
|---|---|
| `install` | Install an `.apk`, `.apkm`, `.apks` or `.xapk`. |
| `run` | Run an app in the foreground (an APK file is installed first). |
| `start` | Start apps in the background. |
| `list` (`apps`) | Installed apps and what each is doing. |
| `status` | Whether an app is running. |
| `stop` | Stop an app, also one that is still starting. `--wait` returns once it has stopped, `--json` prints its session. |
| `resume` | Bring a backgrounded app back. |
| `logs` | The end of an app's session log. |
| `config` | Show or change an app's saved settings (see [per-app settings](#per-app-settings)). |
| `uninstall` | Remove an app with its code and all its data. |
| `clear-data` | Reset an app's saves and settings; it stays installed (see [uninstall and reset](#uninstall-and-reset)). |
| `setup` | Download and build what Asgard needs, in a source checkout (`--check` lists what is missing). |
| `launcher` | Open the desktop app library. |
| `desktop` | Put installed apps in the desktop's application menu, or take them out. |
| `refresh-icons` | Read the icons of apps installed by an older version. |
| `compat` | What is known to work, from the compatibility records. |
| `google` | Sign in to Google (microG) and manage accounts: `sign-in`, `settings`, `accounts`, `remove`, `games-profile` (see [Google account](#google-account)). |
| `realm` | The shared service process apps join: `start`, `status`, `stop [--force]`, `restart [--force]`. |
| `probe` | Load an app's native libraries without starting it, for diagnostics (`--library`, `--preload`, `--no-jit`, `--timeout`). |

`--debug CHANNELS` (before the command) turns on trace channels: audio, binder, dynlink, fault, frame, futex, input, media,
mmap, poll, process, thunk, x11 or all; a realm broker that is already running keeps the channels it started with.

### Installing Asgard

`Scripts/Setup/install-asgard.py` installs a self-contained Asgard so the emulator works without
the source tree. `make provision-asgard` runs it for you. To run it yourself, provision the checkout first (the commands above), then:

```bash
./Scripts/Setup/install-asgard.py              # for your user: ~/.local/share/bifrost/asgard, ~/.local/bin/asgard
sudo make install install-asgard               # or system-wide, under $(PREFIX) (default /usr/local)
./Scripts/Setup/install-asgard.py --dry-run    # after updating the checkout: what would change
./Scripts/Setup/install-asgard.py              # copy only the files that differ
./Scripts/Setup/install-asgard.py --uninstall  # or: sudo make uninstall-asgard
```

Before it copies anything, it checks the checkout. The Android trees must exist, and `aapt2`, `apksigner.jar`,
`adapters.json`, the launcher's `classes.dex` and the manifests that end a complete ART and framework build
(`bifrost-art.json`, `bifrost-framework.json`) must be present and not empty. If not, it names each one and the command that
creates it, and installs nothing. These checks look for the files; they do not compare a tree with its manifest. The ART and
framework tools refuse a tree without a manifest, so the message says to remove it first. The framework tree must also be
current for the checkout's scripts: newer scripts add pinned files to an existing framework in place (the shell, the shared
library jars, the media extractor set), and an install cannot do that later, because its root is read-only. The installer
asks the checkout's `android_framework.py` which of those files are missing on disk or from the manifest (paths only, no
hashing) and names the command that adds them, `python3 Tools/Android/android_framework.py`; a framework built for other
codec adapters or an older schema has to be removed and provisioned again. At run time an installed framework is verified
but never changed: if it lacks a file, the launch fails with the same instructions.

The two microG APKs pinned in `Tools/Android/android_microg.py` are checked by name and size. An install downloads any that
are missing or the wrong size into `build/microg` and checks the SHA-256 of both, because an installed Asgard may be unable
to write into its own tree when an app first needs them. A same-size file with the wrong hash stops the install. `--dry-run` never downloads
and writes nothing, not even to the checkout: it lists the APKs a real run would fetch and counts them in what it would copy.
The target directory is checked before any download too (`--check-prefix` does only that).

It copies what Asgard reads at run time, about 1 GiB at the same relative paths: the scripts and
`Tools/Android` modules, `Tools/android-tools` and `Tools/android-runtime`, `Guest/Android`
(the managed launcher's sources and the codec fingerprint inputs), the framework and ART root
images, the guest adapters, the managed launcher dex and the microG archives. Tests and
build-only sources are not installed. Re-running updates in place: a file is copied when its size,
modification time, mode or link target differs, or, in the framework and ART images, when the SHA-256
their manifests record for it changed (every image file has the same fixed time, so a new image's
file of the old size would otherwise look unchanged). `--verify` also compares contents, which finds a
same-size edit anywhere. Each file is replaced atomically so a running session keeps the file it opened,
the manifests go in last, and files the checkout no longer has are removed. The `.asgard-install` marker records `complete: false` while
a run is in progress, so an interrupted run is reported and finished by the next one. Installed
files are readable by everyone and writable only by their owner (`a+rX`, `go-w`), whatever mode the
checkout gave them, so a `sudo` install also works for other users. Updating an install that root
owns needs root. First installs use `cp --reflink=auto`, so they are near-instant
on filesystems that can share blocks and a plain copy elsewhere.

An installed Asgard cannot write into its own tree, so app state (installed apps, saves, settings)
lives in `~/.local/share/bifrost/android` (`$XDG_DATA_HOME/bifrost/android`), not in the checkout's
`android-state`. Set `BIFROST_ANDROID_STATE` to use another directory, such as an existing
`android-state`, for both layouts; `--state-root` still overrides it per command. Running a package
file (`asgard.py run FILE`, `bifrost-emu FILE`) installs it into that state on first use. The host
needs Python 3.12 or newer and a JDK with `java` and `keytool`, as for the checkout.
`asgard.py run PATH.apk` (also `.apkm`, `.apks`, `.xapk`) installs the file and
then runs its package, as `wine app.exe` does. `install` records the SHA-256 of
the file it installed (`source_sha256` in `package.json`); `run FILE` hashes the
file and, when an installed app with an existing root recorded the same hash,
skips the installer and runs that package (it prints `Already installed ...`).
The run still verifies every installed file, so a modified install is caught.
Skipping needs a hash: an app installed before this field existed is installed
once more, which records it. A changed or different file, or an app installed
from another file with the same package id, takes the full install path, which
verifies signatures and the version, as `asgard.py install FILE` always does.
Upgrades and identical-version reinstalls retain app data and saved settings.
They also bring this build's runtime adapters into the app's root: files that still
match the adapters recorded at the earlier install (an earlier Bifrost's, unmodified)
are replaced, and any other change to them is refused as a modified app root.
An older version requires an explicit downgrade option:

```bash
python3 Scripts/Android/asgard.py install /path/to/older.apkm --allow-downgrade
python3 Scripts/Android/asgard.py run /path/to/older.apk -d
```

`-d` is an alias for `--allow-downgrade`, using the spelling from
[ADB's install options](https://android.googlesource.com/platform/packages/modules/adb/+/refs/heads/main/docs/user/adb.1.md).
Asgard permits this for signed release packages too; the installed signer must
still match and all split/signature/integrity checks still run. Saves, accounts
and launcher settings are retained. Asgard does not convert databases or saves
to an older app's schema; use `clear-data` only if you intend to discard them.

### Setting up from the library, and `asgard setup`

`make android-provision` is the whole recipe; `Scripts/Android/android_provisioning.py` names its steps (runtime, APK tools,
adapters, launcher, framework, ART image, microG) and checks each one's result. In a checkout a step also counts as missing
when what it built no longer matches its sources: the launcher records a hash of every Java source and stub, the adapters a
digest of everything their build reads (`inputs` in `adapters.json`), and the framework tree is checked for files its scripts
add in place. Both builders skip when current (`--force` rebuilds), so the recipe is quick to repeat. `asgard setup --check`
lists what a tree lacks or has out of date (`--json` for the library, exit status 0), and `asgard setup` runs those steps in order after
`find-host-tools.sh` has found the host tools, stopping at the first failure; steps already done are skipped and an
interrupted download resumes. The library asks the check once at start. When a checkout lacks something, a notice offers
**Set up…** (also in the gamepad menu): it says what will be downloaded and built, runs `asgard setup` and shows each step,
and an install that would fail for it is not started. An installed copy has no sources to build from, so for it a missing
step means installing again (`make install-asgard`), and the notice says so instead of offering a button. The step list is
checked against the Makefile and `install-asgard.py` by `Scripts/Android/test_android_provisioning.py`, so a new step in
one must be added in the others.

A run that ends because the host window would not open is explained on its card: `[android] window backend … open failed
(-38)` is no SDL3 (install libsdl3, or `python3 Tools/Fetch/fetch-sdl3.py` in a checkout), an SDL video error naming no
display or device is a session with no desktop (not over SSH or a text console), and anything else points at the log.

Installation names the missing provisioning step (`fetch-android-runtime.py`,
`fetch-aapt2.py`, `fetch-android-package-tools.py` or
`make android-runtime-adapters`) instead of failing on a missing file.

Installation accepts a single APK or a ZIP-based APKM/APKS/XAPK containing one consistent
base/split set. It does not select among bundletool device variants. Use
`--state-root PATH` before `install`, `run` or `probe` to choose a different state directory.
`run --no-jit` uses the interpreter; `--frames N` bounds redraw cycles for tests,
and zero runs until the window closes. Bifrost flags precede its guest ELF.
`probe --no-jit` also uses the interpreter. Repeat `--library` to select a subset;
the default checks all installed ARM64 libraries. Repeat `--preload BASENAME` to
load packaged prerequisites in the given order before each target, with Bionic's
normal `RTLD_LOCAL` scope. No application-specific ordering is inferred.
`--timeout` bounds each process
to 1..300 seconds (45 by default), including its descendants. Diagnostics print
a bounded output tail, reject fatal markers even with exit zero, and return
nonzero if any library fails. A flushed `LOAD_OK` marker records successful
`dlopen` separately from process exit: `loaded, process failed` still fails the
command. This executes native constructors and cleanup;
it is a loading diagnostic, not an APK launch or a side-effect-free inspection.

Use a fresh `--state-root` to evaluate a different runtime without touching the original app state.
A normal app update can replace unmodified adapters as described [above](#installing-asgard).

## Uninstall and reset

```bash
python3 Scripts/Android/asgard.py uninstall org.example.package    # code, runtime copies and all data
python3 Scripts/Android/asgard.py clear-data org.example.package   # saves and settings only
```

Both ask for confirmation on a terminal; scripts must pass `--yes`. They fail
while the app runs (stop it first), for provisioned system apps such as microG,
and for packages that are not installed. A failed uninstall deletion reports the
hidden `.removing-*` directory left in the state root; the app is already gone
from the library.

- `uninstall` renames the app directory out of the library, deletes it (the
  installed code is read-only, so directories are made writable first) and frees
  the app's UID. Google accounts in `<state>/.google` are shared and stay.
- `clear-data` empties `data/user/0/PKG`, `data/user_de/0/PKG`, both ART
  profile directories and `storage/emulated/0/Android/{data,media}/PKG` in the
  install root and the managed root, then recreates the empty directories a
  first start expects. It also deletes the app's Android Keystore keys
  (`data/misc/keystore/bifrost-<uid>.json`). It keeps the installed code, OBBs, other shared storage,
  per-root device settings and accounts, and the `data-backup-*` folders.
  Symlinks inside the data are removed, never followed, and a symlinked parent
  directory aborts the command.

The library window offers both as "Clear data…" and "Uninstall…" in an app's
settings, disabled while the app runs.

## Per-app settings

```bash
python3 Scripts/Android/asgard.py config org.example.package                 # list every setting
python3 Scripts/Android/asgard.py config org.example.package network offline # set one
python3 Scripts/Android/asgard.py config org.example.package --reset         # all back to defaults
```

Settings are saved in the app's `launcher-settings.json` and apply to every
start of that app, from the CLI (`start`, `run`) and the library window alike.
Changes take effect at the next start. A setting you never chose is not stored,
so it keeps following the emulator's default.

A game window follows desktop habits without a setting: **F11** toggles fullscreen and **F9** records a [benchmark](#benchmarks-2026-12-24) (neither key reaches the app), and the
window's size, and whether it was maximised, are remembered per app in `launcher-window.txt` beside the settings and used at the
next start. Position and fullscreen are not remembered; delete the file to forget the rest.
You can resize microG settings and sign-in windows, but they open at the default size each time and never show game stats.
([details](ANDROID_RUNTIME_REFERENCE.md#fullscreen-and-remembered-size-2026-11-07))

Copied text and pictures are shared with the desktop while the app's window has focus: copy on the desktop and paste in the
app, or the other way round. Nothing else is carried. A focused app can read what you copied last, passwords included. To keep an
app's clipboard to itself, turn off "Share the clipboard with the desktop" in its settings, or run:

```bash
python3 Scripts/Android/asgard.py config org.example.package clipboard off
```

([details](ANDROID_RUNTIME_REFERENCE.md#desktop-clipboard-2026-12-04))

The launcher and the CLI edit the same per-app settings. In the desktop launcher:

- **General** has window and input controls, window stats, network, clipboard,
  notifications, Google account access and the application menu shortcut. It also shows
  the bundled Android API and lets you open the app folder, clear data or uninstall.
  Window stats and remembered size apply to the main app, not helper windows such as microG.
- **Performance** has the graphics card, the JIT disk cache and its size, Carry, regions and quick start.
- **Compatibility** has ETC2 texture decoding, Time conversion, the Android
  emulator flag (Runtime default / Off / On) and an editable property list.
- **Benchmarks** has the app's [recordings](#benchmarks-2026-12-24): one's figures, or the two latest versions compared, to copy, show in the
  file manager or delete. The gamepad layout has a **Benchmarks…** row under **Performance**, and a game's menu has the same pages.

The gamepad layout has the same tabs, switched with the shoulder buttons, a click, or Ctrl+Tab and Ctrl+Shift+Tab. Its **Compatibility** tab
starts with **How it runs**, which opens the test's result and tips. Opening the app folder, clearing data, uninstalling and restoring the
defaults are on a tab of their own, **App**.

For the emulator flag, **Off** stores `property.ro.kernel.qemu=0`; arbitrary saved values
are preserved as a Custom choice. Native-only apps show the device controls
disabled because that launch path does not consume them.

Add or remove properties in **Compatibility** or use the CLI. **Copy from another app** there lists the apps that have a
`phone`, properties or a graphics card name of their own and puts the chosen app's in place of this one's; the emulator flag stays. The
gamepad layout has both, as rows of its settings page (see Gamepad below).
Duplicate names, invalid property names and invalid values keep the dialog open
with an error. **Restore defaults** stages removal of all saved choices;
Save applies it and Cancel discards it. Changes never clear app data. The
bundled runtime is identified rather than offering an unsupported Android
version selector. Runtime version switching, permission policy editing and
backup/restore are not part of this profile editor.

While an app starts, its session records the current preparation step: installed
file verification, media setup, Android runtime preparation, app-code optimization
or process launch. The session sidebar shows that step and updates elapsed time
even when no new log output arrives. Before guest output exists, Open full log
opens the preparation log; it switches to the guest log once that has output.
ART optimization can take time after a runtime rebuild; Starting does not itself
mean the game process has already launched.

| Setting | Values | Effect |
|---|---|---|
| `window_stats` | `on`, `off` | `--window-stats` / `--no-window-stats` (off by default: the window shows only the app's title) |
| `window_stats_mode` | `minimal`, `normal`, `overlay` (or `1`, `2`, `3`) | `--window-stats-mode=` while `window_stats` is on: title only, title and in-window overlay (default), or overlay only; see [window stats](../window-stats.md) |
| `back_key` | `escape`, `backspace`, `delete`, `f1`, `f2`, `f12`, `none` | host key delivered as Back (`BIFROST_ANDROID_BACK_KEY`) |
| `enter_key` | `enter`, `dpad_center`, `button_a` | what Enter sends outside a text field, for games with their own cursor (`BIFROST_ANDROID_ENTER_KEY`); `button_a` reports a gamepad source |
| `jit_disk_cache` | `default`, `on`, `off`, `verify` | reuse of JIT translations across launches (`BIFROST_JIT_DISK_CACHE`); `default` follows `[jit] disk_cache`. Subway Surfers starts with `on` (`compatibility.json`). The settings show how much the app has stored and open its folder (`~/.cache/bifrost/jit/<package>`), except in Game Mode |
| `jit_disk_cache_mb` | `default`, `128`, `256`, `512`, `1024`, `2048`, `4096` | on-disk budget of that cache for this app (`BIFROST_JIT_DISK_CACHE_MB`); `default` follows `[jit] disk_cache_mb`, normally 1024. All apps together stay within **Library menu → Disk cache limit…** (8 GiB unless changed; `bifrost-emu --jit-disk-cache-limit SIZE`): the ones unused for longest are removed |
| `jit_carry` | `default`, `on`, `off` | keeps guest registers in host registers across branches (`BIFROST_CARRY`, on by default). Code loaded from the [disk cache](../../../External/frostjit/Docs/JIT.md#persistent-translation-cache) starts without it and gets it once it runs often. |
| `jit_regions` | `default`, `on`, `off` | experimental: translates a hot path through several calls as one piece (`BIFROST_REGIONS`, off by default). See [regions](../../../External/frostjit/Docs/JIT.md#regions-experimental-off-by-default). |
| `jit_quick_start` | `default`, `on`, `off` | gives new code a simple translation first (`BIFROST_QUICK_START`, on by default). See [quick start](../../../External/frostjit/Docs/JIT.md#quick-start). |
| `controller` | `auto`, `gamepad`, `cursor` | what a gamepad does for an app that only takes touch (`BIFROST_ANDROID_CONTROLLER`): `auto` (the default) leaves the pad a pad and lets Start and Select pressed together turn a touch cursor on and off (left stick moves, A touches, X is a second finger; the triggers slow and speed it); `gamepad` never has a cursor and leaves Start and Select to the game; `cursor` has it on from the start. See [Touch cursor](ANDROID_RUNTIME_REFERENCE.md#touch-cursor-2026-11-07) |
| `window_mode` | `resizable`, `keep` | `resizable` (the default) lets the host window resize the app's display; `keep` gives the app a fixed panel of the shape it opened at, scaled to the window and pillarboxed, as Android does for `resizeableActivity=false` (`BIFROST_ANDROID_WINDOW_MODE=keep`): for a game that draws wrongly in a window of another shape. See [Window shape](ANDROID_RUNTIME_REFERENCE.md#window-shape-2026-10-28) |
| `resolution` | `window`, `720`, `1080`, `1440`, `2160` | the size the app draws its display at, as the short side in pixels (`1080` is 1080x1920 or 1920x1080), which the host window scales to its own size (`BIFROST_ANDROID_RESOLUTION`); `window` (the default) follows the window. A game that keeps the size it started with, such as a Unity game, draws at the small size the window opened at and looks soft once the window grows; a bigger value is sharper and costs more to draw |
| `rotation` | `keep`, `reshape` | what happens to the window of an app whose shape is fixed (not resizable, `window_mode=keep` or a `resolution`) when it turns between portrait and landscape: `keep` (the default) leaves your window alone and turns the app inside it; `reshape` gives the window the app's new shape each time (`BIFROST_ANDROID_ROTATION=reshape`), which can reach past the edge of the screen |
| `frame_rate` | `display`, `60` | how often the app's display refreshes: `display` (the default) follows the monitor the window opens on, up to 240 Hz (a faster monitor runs at a whole fraction of its rate, 60 Hz when the rate is unknown), so a game that draws once per refresh runs at 165 FPS on a 165 Hz monitor; `60` fixes it at 60 Hz (`BIFROST_ANDROID_REFRESH=60`) for a game that runs too fast or unevenly above that, and for a game capped at 30 or 60 FPS on a monitor whose rate 60 doesn't divide into (see [Frames on a fast monitor](#frames-on-a-fast-monitor-2026-12-01)) |
| `graphics_card` | `auto`, `dedicated`, `integrated` | which card the app draws on, on a PC with two (`BIFROST_GRAPHICS_CARD`; `--graphics-card CARD` for a program started with `bifrost-emu`). With `dedicated` or `integrated` a Vulkan app finds that card alone, and OpenGL gets the driver's own switch (`DRI_PRIME` with Mesa, PRIME render offload with NVIDIA's driver) unless you set one yourself. `auto` (the default) leaves it to the app and the drivers. A PC without a card of that kind uses the default one |
| `graphics_api` | `auto`, `opengl` | which graphics interfaces a managed app finds: `auto` (the default) offers Vulkan and OpenGL ES and the app chooses; `opengl` leaves `ro.hardware.vulkan` empty, so Android's Vulkan loader finds no driver and lists no graphics card. An app that supports both should then draw with OpenGL ES; one made only for Vulkan does not start. A saved `property.ro.hardware.vulkan` wins over it |
| `menu_entry` | `on`, `off` | whether the app gets a launcher in the desktop's application menu (see [Menu entries](#menu-entries-2026-11-04)); unset follows `asgard desktop --default` (off at first: nothing is added to the menu until you ask) |
| `bionic_time` | `stock`, `inverse-v1` | [Android time conversion](ANDROID_RUNTIME_REFERENCE.md#managed-time-conversion) for managed apps. Use `asgard status PACKAGE` to see the choice used at launch. |
| `network` | `auto`, `offline` | `offline` sets `BIFROST_ANDROID_OFFLINE=1`: the app's sockets cannot reach anything beyond loopback (`ENETUNREACH`), names do not resolve, and Android reports no network |
| `google_account` | `on`, `off` | whether the app may use the Google account you added to Asgard (see [Google account](#google-account)). Unset, only an app that already had the account has it; an app that has it can likely read the saved sign-in |
| `amd_etc2` | `on`, `off` | `on` (the default) decodes ETC2 textures of OpenGL ES apps on the graphics card and leaves AMD out of the renderer name, on AMD cards without ETC2, and offers ETC2 to Vulkan apps on any card without it; `off` sets `BIFROST_ANDROID_AMD_ETC2=0` |
| `phone` | `own`, `s24-ultra` | the phone a managed app is told it runs on, for a game that turns on higher resolution or quality only for phones it knows: `own` (the default) is Bifrost's device; `s24-ultra` is a Galaxy S24 Ultra (brand, manufacturer, model `SM-S928B`, device, product name, chip `SM8650`) with `Adreno (TM) 750` as the graphics card name. A saved `property.*` or `gpu_name` wins over it. The build fingerprint stays the image's |
| `gpu_name` | any text up to 255 bytes, such as `Adreno (TM) 750` | the graphics card name the app sees in Vulkan and OpenGL ES (`BIFROST_GPU_NAME`), for a game that picks its quality by a list of phone chips. Unset (the default; `--reset`), it sees your own card. Only the name changes: the vendor, the limits and the features stay the card's. Bifrost never sets it for you, and an online game may have rules against it |
| `clipboard` | `on`, `off` | `on` (the default) shares copied plain text with the desktop while the app's window has focus; `off` sets `BIFROST_ANDROID_CLIPBOARD=0`, and the desktop clipboard is then neither read nor written for the app |
| `notifications` | `ask`, `allow`, `block` | whether the app may post notifications. `ask` (the default) keeps them off until the app asks for the permission, then shows Android's own question in the app's window and saves your answer here; `allow` and `block` answer for the app (`BIFROST_ANDROID_NOTIFICATIONS`). An answer you or the question saved can't be changed by the app. An allowed app's notifications show on the desktop through its notification service, and clicks, buttons and dismissals go back to the app ([details](ANDROID_RUNTIME_REFERENCE.md#desktop-notifications-2026-12-09)) |

### Frames on a fast monitor (2026-12-01)

The app's clock runs at your monitor's rate, so a game that draws once per refresh runs at 165 FPS on a 165 Hz monitor. A
game that caps itself at 60 or 30 FPS is a different case: its frames only land evenly when the rate divides by its cap.
60, 120, 180 and 240 Hz divide by 60 and by 30, so a capped game keeps its frame rate there. 144, 165 and 200 Hz do not:
at 165 Hz a 60 FPS game skips between two and three refreshes and settles at 55 FPS, and a 30 FPS game at 27.5. Set Frame
rate to `60 Hz` on those monitors to keep a capped game exact. Phones switch the screen to a rate the game's frame rate
divides into; Bifrost doesn't yet ([roadmap](../../Project/roadmap.md#whats-next)).

An app can carry built-in defaults: the `settings` object of its entry in `Scripts/Android/compatibility.json` (any setting above
except `property.*`; `test_android_package.py` validates them). They apply under what the user saved: `asgard config APP` shows an
unset one as `keep (default for this app)`, a saved value (including `resizable`) overrides it, `--reset KEY` returns to it, and
the library's settings page shows it and writes only a change. Doki Doki Literature Club, Geometry Dash Lite and Family Island ship `window_mode=keep`; The Battle Cats and both versions of Umamusume ship `frame_rate=60`.

Managed apps also accept `property.NAME` settings. These override Android
properties in this app's generated runtime, without changing the shared image:

```bash
python3 Scripts/Android/asgard.py config com.cygames.umamusume property.ro.kernel.qemu 0
python3 Scripts/Android/asgard.py config com.cygames.umamusume property.ro.kernel.qemu
python3 Scripts/Android/asgard.py config com.cygames.umamusume property.ro.kernel.qemu --reset
```

A saved value wins over the image and over Bifrost's own values, the device name included. Setting
`property.ro.product.model` (or `brand`, `manufacturer`, `device`, `name`) also sets the copies Android keeps per
partition, such as `ro.product.vendor.model`, unless you set one of those yourself.

Values must be trimmed text without control characters, at most 91 UTF-8 bytes;
an empty string is allowed. `config` lists saved overrides and `config --json`
includes them. The launcher library preserves them when saving its other settings.
They survive app upgrades, downgrades and managed runtime reprovisioning.
Changing or resetting an override rebuilds the generated runtime at the next
start, preserving app data; reset restores the verified image's property values.
The generated property file is checked with the runtime inventory, so edit the
saved configuration rather than `managed/rootfs/debug_ramdisk/adb_debug.prop`.
This supports the managed Android runtime; native-only Activity launch does not
consume these overrides.

Precedence, highest first: an explicit command-line option or an environment
variable you exported (for example `--window-stats`, `BIFROST_ANDROID_OFFLINE=0`),
then the saved setting, then the emulator default. Unknown or malformed values in
the file are ignored. Media decoding is not a per-app setting: its routing belongs
to the shared realm broker.

### Time played (2026-12-30)

```bash
asgard stats                                   # every app, the most played first, with today and the last 7 days
asgard stats APP                               # one app: also its average and longest session, first and last played
asgard stats --json                            # the numbers, in seconds, with the time of each day
```

- A session counts while its app runs in front, loading included. Time in the background (a minimised window, **Return to app**) does not.
  `Session.update` keeps the seconds in `session.json` (`played_seconds`), at least once a minute, so a crash or a power cut loses a minute at most.
- Session records go after a week, so `android_playtime.collect` adds them to `STATE/.playtime/PACKAGE.json` when a session ends, before the next
  launch prunes them and before an uninstall. Clearing an app's data or removing it keeps its time.
- Sessions from before 2.6.2 count from start to end, background included, and those whose record was already gone are not in the total.
- A session counts for the day it began. System apps (microG) are left out.
- The library shows an app's total on its card, and after the last session in the gamepad layout, from one minute on (`played_seconds` in
  `asgard list --json`), and counts it live while the app is in front.

### Benchmarks (2026-12-24)

**F9** in an Android app's window starts a recording and ends it; the app never sees the key. On a controller, hold **Select** and click the
**right stick**: the app sees Select pressed and released, but not the click. With `controller gamepad` both buttons are the app's. Closing the window ends one too, before the app hears of it, and after
30 minutes it ends by itself. While it runs, the file is written again every 5 seconds, so an app that crashes, ends its own process or is stopped
leaves a whole recording without its last seconds. The figures show in the window for 20 seconds, whatever `window_stats` says, and the recording goes to
`benchmarks/DATE_TIME.json` in the app's state folder. Without a launcher, `BIFROST_BENCHMARK_DIR` names the folder.

```bash
asgard benchmark                               # apps that have recordings
asgard benchmark APP                           # its recordings, numbered
asgard benchmark APP 3                         # everything about one
asgard benchmark APP --compare 1-3 4-6         # two groups side by side; a Bifrost version names all of its recordings
asgard benchmark APP --json                    # the files' contents, every frame time included
```

- Frame times are the gaps between presents (`Source/System/Graphics/Display/Benchmark.cpp`). A freeze in a visible window counts. Time while the
  window is minimised or covered does not, and `pauses` says how often that happened.
- "1% low" and "0.1% low" are the frame rate that 1% and 0.1% of the frames fall to or below, worked out as in MangoHud. A few freezes in a
  long run barely move the 1% low; the longest frame and the frames over 25, 50 and 100 ms show those. Recordings in the older `format` 1 averaged
  all of those slowest frames, so their lows are worked out again when they are read; the files stay as they are.
- "CPU a frame" is processor time, from the threads' own clocks: the busiest thread's and the whole emulator's. It still shows a difference
  when both runs sit at the game's frame limit.
- A comparison calls something better or worse only with two or more runs on each side that don't overlap. It names what else was
  different: window, graphics card, game version, spoofed device or settings. The file keeps those settings, never a property's value beyond the
  device facts that **Copy report** also shows.
- "In use on average" is the whole computer's processor and graphics card. "Most memory held by Bifrost" is the most RAM and VRAM the
  session held at once, read every second.
- The full memory reading walks page tables, so a recording begins after one (within about a second) and then follows the kernel's counters
  ([details](../window-stats.md)). Reading the sensors goes on, so it is part of every run.

## Compatibility status

```bash
python3 Scripts/Android/asgard.py compat                         # installed and recorded apps
python3 Scripts/Android/asgard.py compat com.example.package     # status, evidence and known issues
python3 Scripts/Android/asgard.py compat game.apk                # the same, for the package an .apk declares
```

`Scripts/Android/compatibility.json` records what has actually been observed
per app, in five categories: `playable` (a person played it and confirmed
gameplay), `flaky` (played but crashed too often to count as playable), `title` (reached its title, login or main menu on screen),
`runs` (a bounded session reached its window and surface without a fatal
error; nothing more is claimed) and `blocked` (it starts, then the app itself
ends the session). An installed app with no entry is `untested`. Every entry
carries its evidence, the date and, where known, the version, and many link to
an app page under `Docs/Apps/`. The library's app settings show the same text.
This is documentation of past observations, not a guarantee for other
versions, devices or Google-account states; update an entry only from a new
observation, and keep the claim no stronger than its evidence. A test checks
the file's structure and page links.

## Desktop library

`python3 Scripts/Android/asgard.py launcher` opens the optional Qt app
library using the same install and session supervisor as the CLI. An app it starts shows up in a system monitor as
that app (with the name and icon of its menu entry), not under the library window. On a desktop it opens in a window with the
grid of cards described here; in Steam's Game Mode it opens full screen in the gamepad layout (see Gamepad below). The library
menu switches between the two and remembers the choice.

In the desktop layout each card shows a rounded icon tile, the label, a compatibility pill, version and install date, and one line about
the latest session ("Opened Today 1:08 PM", "Running for 25:07", which counts while the app is in front, or in red what went wrong, such as "Crashed in native
code"), the time played, with Open/Stop, per-app settings and last-session buttons. Colors come from the desktop
palette and the icons are drawn by the launcher, so the look does not depend on an icon
theme. A padded launcher bitmap is cropped to its visible pixels so every tile fills; an app
without an icon gets a tile in one of ten fixed colors with its initial. Cards stretch
between 208 and 280 px to fill the row, and the column count follows the viewport width.
A running or starting app carries a status chip and its Open button becomes a red Stop.
The compatibility pill shows the app's status from `Scripts/Android/compatibility.json` with an icon and a color:
Playable (green), Works (green, for an app that isn't a game), Flaky (amber), Blocked (red), Starts or Unknown (gray, for an app with no
entry). Hovering it shows the recorded notes. An app's **Settings → Compatibility** starts with the pill and
the first sentence of its result in the desktop layout; hovering that says the rest too.

Double-click, Enter or Space plays (or stops) the focused card, arrow keys move between
cards (the first press selects one). Down goes through a card's own buttons to the next row, Up from the top row to a notice's buttons and to the search box, and Left
and Right along the buttons beside it. Right from a card's last button, or from the last card of a row, goes into an open last-session drawer
and Left back, and Down from the last row reaches the developer options; Enter or Space presses the button with the focus, Esc leaves the search, and the context menu or Menu key offers Open/Stop, app settings, last session,
clear data and uninstall (the last two are disabled while the app runs). Search matches the
label or package ID, and Sort offers Name or Recently opened. Dropping `.apk`, `.apkm`,
`.apks` or `.xapk` files anywhere on the window installs them one at a time (the Install
button accepts several files too), and a failure in one does not stop the rest. The window
size and sort order are remembered (Qt settings, `Asgard/Library`). The library refreshes every 1.5 s
while the window is focused or an app starts or stops, every 10 s otherwise, and not at all while
it is minimized; it refreshes at once when the window is activated or a running app's session folder changes. Package IDs, library
paths and Java call tracing are grouped under Developer. (There is no interpreter checkbox: `asgard run --no-jit`
covers that debugging use.)

### Gamepad

A gamepad drives the library without a keyboard or mouse (`Scripts/Android/android_gamepad.py`). Qt 6 has no gamepad module, so the
library reads pads through SDL3's gamepad API with ctypes (the library the Android window needs anyway: `libSDL3.so.0` from the
system, else the copy `make bootstrap` builds into `Tools/sdl3` or `PREFIX/lib/bifrost`; without SDL3 the library works as before).
The pad becomes key presses on the focused widget, so cards, menus and dialogs all work: the d-pad or left stick moves, **A**
plays, stops or presses (Space on buttons, check boxes and combo boxes), **B** closes the menu, dialog or details drawer (it never
quits the library; with none of them open it leaves full screen), **Y** opens the card's menu, **Select/View** opens the focused app's last session (what a mouse opens with the card's history button or its red line; the hint bar shows it only when there is something to look at), **X** changes the sort order, **LB/RB** jump a page of cards or a row's width of tiles (or change tab in a
dialog) and **Start** opens a library menu with Install APK, Google account, sort, the layout, full screen and Quit. In the desktop
layout the d-pad goes where the arrow keys do: a card's own buttons, the search box and the buttons at the top, notices, the last-session
drawer and the developer options; **B** goes back to the cards. Each press runs in a timer of its own (`connect`): what it opens can run an
event loop, and the timer that reads the pad would stop in there. In a dialog
Up and Down walk the focus order. Face buttons are named as the pad names them (A or Cross), by position: the bottom one confirms.

In the gamepad layout an app's settings are a large panel over the library (82% of its width, 90% of its height, the library in view
behind it), translucent so the app's art shows through, with the console's header at its top: the app's icon and name large.
Below it are the tabs, and under them large rows, one per setting, over the same widgets the desktop
dialog uses (so saving and validation are the same): Up and Down move between rows, **Left and Right change the value** (a choice
steps through its options and wraps; A steps on too), A switches an On/Off row, **Y** restores the defaults, **Start** saves and
**B** cancels, and the rows that do something (Save and Cancel on every tab, Clear data, Uninstall and Restore defaults on **App**) act on A. A row whose setting
does not apply (Stats layout while the stats are off, Clear data and Uninstall while the app runs) is dimmed and skipped.

For a managed app the page also has a row per device property. A on one changes or removes it; **Add a device property…** offers the
usual names (model, brand, manufacturer, device, product name, chip) and **Another property…** for any other, and **Copy the device
of another app…** does what the desktop dialog's button does. A on **Graphics card name** lists the names and takes one of your own.
These open sheets; a sheet with a line to type in names Steam's on-screen keyboard (STEAM + X) on SteamOS and in Game Mode.

A mouse works on every row: a click does what A does, and on a choice's value it steps back or on, by the half it lands on. A click on a
hint below the rows does what its button does. A click beside the rows changes nothing and leaves the row its focus.

In the gamepad layout (and from the keyboard's Menu key) nothing opens as a window of its own: the card menu (Y), the Start menu,
the confirmation before Clear data or Uninstall, and the settings page are drawn inside the library window, over a dimmed
backdrop, and the cards underneath cannot take the focus or a click. A popup menu or message box is a separate window that takes
keys and focus differently from the cards the pad steers; one froze at "Uninstall" for the maintainer. A sheet's rows are the same
large rows as the settings page: Up and Down move, A chooses, B or a click on the backdrop closes it, and the focus returns to
where it came from. The settings page opens as that page, not as a modal window of its own, so it comes up at once and the pad
keeps steering it: A changes a row, Start saves, Y restores the defaults and B cancels. A mouse's right-click menu and the desktop
layout's dialogs are unchanged.

In the desktop layout the dialog is the one a mouse uses, and a pad drives it too: Up and Down walk the controls, A toggles a
check box or opens a combo box's list (Up, Down and A choose in it), LB and RB switch between General and Compatibility, and the
device-property table keeps Up and Down until its cursor is on the first or last row and then lets go. A ring is drawn around the
control that has the focus, since check boxes and combo boxes show none of their own under the library's stylesheet. Typing a
property name or value needs a keyboard: on SteamOS, Steam's on-screen keyboard types into the focused cell.

In Steam's Game Mode, or once it is chosen in the library menu, the library opens full screen in the **gamepad layout**. The
focused app is shown large: its name, compatibility pill, one status line (which counts the running time in seconds while it
runs), and Open and Settings buttons, over its own icon blurred and darkened to fill the window. All apps sit in one row of
icon tiles along the bottom; Left and Right move along it, and the focused tile grows and gets a white ring with a dark edge,
so it shows over a pale icon; the ring is faint while the pad is on Open or Settings. The row fades out at an end that has more
tiles beyond it. A dot on a tile
means the app is running (green), in the background (grey) or starting (amber). A small icon on a dark disc in the corner says what the compatibility list records
about the app: the same icon the compatibility pill shows (a check for playable, a warning triangle for flaky, a struck-through circle for
blocked, and so on). An app with no recorded
status has no badge. The layout has its own dark colors whatever the desktop theme, a clock
at the top right, and a bar of button hints at the bottom (A reads Open, Stop or Return to app). Tile and type sizes follow
the window's height, the hints, menus, settings page and clock included, so it also works in a window. Its caps for Start and Select show the three-line and two-screen symbols
the pads print on those buttons, not the words. Up from the row moves the pad to the focused app's Open button, Down to
Settings and Down again back to the row, and A presses the one it is on (the A hint names it, and the button under the pad
draws a ring in the desktop accent colour). A click on a hint does what its
button does, which is how a mouse reaches the Start menu; a double click on a tile plays the app that its first click selected, though
the tiles have moved by then. Nothing on this screen needs a keyboard or mouse (search, Install,
Google account, Updates and Developer are left out; Start has Install, Google account and updates).

The layout is the `layout` setting (Qt settings, `Asgard/Library`): `desktop` for the grid of cards, `big` for the gamepad
layout. The Library menu writes it, and the choice then holds everywhere. Without one (or with the `auto` of earlier versions)
the library uses the desktop layout, and the gamepad layout in Game Mode. Each layout remembers its own sort order: the grid
starts by name (`sort`), the gamepad layout with the game played last (`sort_gamepad`).
Open it with the **Library menu** button on desktop, the clickable hint in the gamepad layout, **Alt+L** in either layout,
or controller **Start/Options**. Choose **Gamepad layout** or **Desktop layout**. Switching to gamepad layout also goes
full screen. In Steam's Game Mode or a gamescope session the
library opens full screen in either layout, and `asgard launcher --fullscreen` does that anywhere. Game Mode is recognised by
`SteamGamepadUI=1` (what one forum report found Steam setting; Valve documents no such variable) or `GAMESCOPE_WAYLAND_DISPLAY`,
neither verified here. When an app ends, the library in the gamepad layout asks for the focus back; a maximised library
stays maximised.

Only a library window in front reacts: a game started from the library reads the same pad, so a press there never also launches
or stops something here, and a button still held when the library returns is ignored until it is released. A pad that fails is
switched off for the session with its error on stderr; `BIFROST_NO_GAMEPAD=1` turns gamepad control off.

To see whether the library sees a controller, look beside the app count in its header: it reads "6 apps · Steam Controller
connected" while one is in use. If gamepad control is off, `asgard launcher` says why on stderr and in its log (SDL3 missing, no gamepad support,
the opt-out). `python3 Scripts/Android/android_gamepad.py` is a live diagnostic: it lists the controllers SDL3 finds and prints
each button or stick change and the library action it makes, so it shows which step fails (no controller found, a controller
whose presses never arrive, or presses that do arrive). `BIFROST_GAMEPAD_DEBUG=1 asgard launcher` traces, on stderr, what the running
library does with each press: the window being in front or not, the action, and whether the library, a dialog or a key press on
the focused widget took it. Ctrl-C ends the library cleanly.
The library keeps a log in `<state>/.asgard/launcher.log`, beside `broker.log`: each command it ran and how long it took, every notice it
showed, and how it ended; a crash also writes the Python traceback there. Refreshes are logged only when they fail, and the error
text of Google account commands is left out. Once the file passes 512 KiB the next start keeps it as `launcher.log.1`. Attach it to a bug report.
On SteamOS, add the launcher as a non-Steam game and give it a **gamepad** controller layout: Steam's default for such
shortcuts is keyboard and mouse, and the library then sees no pad at all. Steam sets `LD_PRELOAD` to its overlay for 32-bit and
64-bit programs; `asgard` takes the 32-bit one out (`drop_foreign_preloads`), or every program it starts says on stderr that it was
ignored. The 64-bit one stays. On 2026-11-08 a plain shortcut on a Deck could not reach the Android library until such variables were
unset (which ones was not recorded); Game Mode has started games since 2026-12-22. Subway Surfers works there (the maintainer,
2026-12-23); until 2.2.2 it stayed black after its opening screen, from an EGL attribute Mesa refuses on X11. The gamepad layout was
built and tested with a fake pad on Qt's offscreen platform; in Game Mode the library lists the Deck's own controls as connected.

Times on the cards follow the user's clock: GNOME, Unity, Budgie and Cinnamon keep a setting of their own (`gsettings`), and
otherwise the time locale decides, through Qt's locale data, since `nl_langinfo` needs a generated locale on glibc and always
says 24-hour on musl. The choice is read once, when the library starts.

An app with native code and no `arm64-v8a` build, across all its splits, is refused: Bifrost runs ARM64 only. Install, and a
launch of one installed before this check, print `No ARM64 code: this app is ARM 32-bit only (armeabi-v7a)` or the same with x86, and
exit with status 3 (`EXIT_UNSUPPORTED_ABI`), as a 64-bit-only device answers `INSTALL_FAILED_NO_MATCHING_ABIS`. An app with no
native code at all is not affected.

Install records now retain the base APK's label/version and a bounded launcher
bitmap; older records recover labels and versions from their saved base report.
An adaptive icon wins, because that is what a device shows; its bitmap fallback can be unrelated art (FNAF Mobile Port's is
the Catrobat template's panda). It keeps its two layers (a colour, or the densest bitmap across the base APK and its splits;
`adaptive_icon` in `package.json`) and the card composes them as Android does: each layer is 108 dp and the inner 72 dp show.
A foreground wrapped in `<inset android:inset>` is shrunk by that fraction (`foreground_inset`). A layer that is a vector, a
per-side inset or another wrapper is not composed, and the app falls back to a dense daytime bitmap from the declared launcher
resource, then that resource's bitmap fallback. The library runs `asgard.py refresh-icons` for a record older than
`ICON_VERSION`, without a reinstall; it also rewrites the menu entries, which may name the replaced bitmap.

A red line means a run really went wrong, and clicking it opens the drawer. `explain_ending` decides from the session and its
log: a known crash signature names the crash, as does an exit status of 128 plus a fault's signal (139 is SIGSEGV), a
session lost by the supervisor is "Ended unexpectedly", and an outside
SIGKILL is "Ended from outside". A session's time limit and an app killing its own process with no crash in the log (Android
apps often quit this way) are not failures, so the card just says when it was played. With no known cause it says "Last run
failed". Ad and Play services errors never count as the cause.

`android_crash.py` reads an uncaught Java error from the log: the trace that `ManagedLauncher.main` printed directly before
the exit, or Android's own `FATAL EXCEPTION` lines. A trace an app printed earlier and went on after doesn't count. The error at
the bottom of the trace decides. "Not supported yet" is a service call Bifrost refuses (`UnsupportedOperationException:
<service>.<method>` thrown by a `Framework*` class), an Intent no Activity answers, or a call on a system service that is null;
`SERVICES` and `ACTIONS` hold the plain words for them. Anything else is "Crashed in Java code". The library says it in general words
only (`CAUSES`): the exact feature or error is in the report and the terminal, and the drawer lists the log's lines with the developer
options open. After a failed run the drawer has **Copy report**: app, version, system, CPU, every graphics card with its kernel driver and the Mesa
or NVIDIA version (read from `/proc`, `/sys` and the installed libraries when the button is pressed, so not from the run itself),
what the app was spoofed as and the device names it read (`android_settings.device_facts`, from the settings the launch kept in the session's `device`;
other changed properties by name only, since a value can be a serial number),
what happened and the trace, or the fault lines of a native crash. It never copies other log lines, since a log also holds the text of the app's windows, and
`android_crash.private` takes out the home folder, user name, mail and web addresses, and long tokens.
An app that exits with status 0 is quiet too, except when its log shows Google Play's licence check failing
(`LicenseClient: Error while checking license`, from the pairip app protection some games ship with, which asks
the Play Store app to confirm the install and quits when it cannot). The card then says "Play licence check failed" (the drawer explains
the rest), the terminal prints the same, and Flying Gorilla 5.2.13 is an example. Bifrost has no Play Store and does not
fake the answer, so such an app cannot run here; the line only says why it stopped.

### Menu entries (2026-11-04)

Asgard registers a game’s name and icon so KDE System Monitor can show them in **Applications**, even without
a shortcut. This doesn’t put an icon on the desktop or in the application menu. The **Processes** view still
shows the individual programs. If a game was already running when you upgraded, restart it.

To add a shortcut under **Games**, turn on **Application menu** in the game’s settings or run
`asgard config PACKAGE menu_entry on`. Turn it off to hide the shortcut without losing the game’s identity.
For apps without a preference, `asgard desktop --default on` enables shortcuts and `--default off` hides them.
The default is off.

The window, systemd scope and desktop record all use `asgard-PACKAGE`. The record lives in
`$XDG_DATA_HOME/applications` (normally `~/.local/share/applications`) with a `.desktop` suffix.
`NoDisplay=true` hides it from the menu. The game uses its own PNG, or Asgard converts an adaptive, JPEG
or WebP icon to `desktop-icon.png` with Qt. If there’s no usable icon, the desktop can use a generic one.
An explicit `SDL_APP_ID` overrides the window ID.
A game keeps the desktop's screen on while it runs. An app is a game when its manifest says so (`appCategory="game"` or
`isGame`). Any other app keeps it on only while it asks Android to, with `FLAG_KEEP_SCREEN_ON` on a visible window or a screen wake
lock, as for a video. In the background (**Return to app**) no app does. The request carries the same ID, so KDE's power widget
shows the record's name and icon. Set `SDL_APP_NAME` to use another name there.

Install and icon refresh update the record. Uninstall removes it. Older installs get a missing record on their
next launch, or run `asgard desktop` to update all games now. Automatic updates only apply to the default
state root. Set `ASGARD_DESKTOP_ENTRIES=0` to disable them, then run `asgard desktop --remove` to remove
existing records. Asgard leaves manual entries and records from another state root alone.

Per-app settings are described under [Per-app settings](#per-app-settings).
The last-session drawer shows saved outcome/timing and
recognized error signatures from at most the final 16 MiB of its log; those
counts are a bounded log summary, not a diagnosis or gameplay result.

## Google account

Experimental: some apps and Google services may not work with it. The library window's "Google account…" button opens the device's Google
accounts: the signed-in list, "Sign in with Google…" (microG's own window with
Google's embedded sign-in page; the password goes to Google, not to Asgard),
"microG settings…" and "Remove". The same actions exist on the command line:
`asgard.py google sign-in|settings`, `google accounts [--json]` and
`google remove ACCOUNT`. You sign in once, but an app gets the account only after you switch it on, in the app's
settings ("Let this app use your Google account") or with:

```bash
asgard config APP google_account on
```

An app that already had your sign-in keeps it. New apps start without it, and Google windows they ask for are refused;
the library says so. For managed apps with access off, the Play Games SDK's local sign-in request returns
`RESULT_CANCELED` before opening an activity or pausing the caller. Requests with access on keep the normal
sign-in path. Switching an app off removes the sign-in and microG's data from its folder, at once if the app
isn't running. The maintainer reports that Google sign-in works in Arknights,
Azur Lane and Zenless Zone Zero; Hungry Shark World also signs in to Play Games (2026-11-25), but another
game's own Play Games sign-in can still fail. See the
[runtime guide](ANDROID_RUNTIME_REFERENCE.md#google-accounts-and-sign-in-2026-10-20) for
the account service and its limits. When an app itself starts a Google
screen (a Google Sign-In button, `AccountManager.addAccount`), it opens in the
same kind of separate window and returns to the app; the library window then
says which app asked, and the dialog's hint names it.

The saved sign-in is not encrypted. Asgard keeps it, and every app's folder, closed to other users of the computer, but
a copy of the state folder (a backup, or a zip of a checkout with `android-state` inside) carries the sign-in with it.
An app you switch on can probably read it too, so allow only apps you trust.

## Optional real Media NDK bundle

The Media NDK can run as guest ARM64 code through Bionic. Provision the actual
Android 15 implementation from the pinned LineageOS 22.2 arm64 image (LineageOS
is Apache-2.0; the Android SDK system images are not redistributable); the NDK's
`.so` link stubs are not runtime libraries:

```bash
python3 Tools/Android/android_media.py
python3 Scripts/Android/android_package.py --state-root android-state/real-media \
    install /path/to/package.apkm --media-root build/android-media
```

Provisioning requires `debugfs` and `readelf`; it unpacks the image's APEX
payloads itself, so no `lpunpack`, which Ubuntu does not package, is needed. The
download is about 350 MB (1.1 GB for the whole image); extraction
needs several GiB of temporary disk space. It reads an ext4 system image and
APEX payloads without mounting filesystems. The image and complete extracted
file set are SHA-256 pinned. The source image cache and existing bundles are
verified before reuse; a modified bundle is rejected, and the bundle records the
image's provenance.

#### The Android pack

The pack is the pinned LineageOS image with only the files that setup takes from it, as an xz-compressed ext4 image with the
same paths. The provisioners read it as they read the whole image and check the same digests, so both give the same result.
`android_media.py` pins its size and SHA-256. It has a GitHub release of its own, `android-15-files`, which all Bifrost
versions share.

Make a new one when the image changes, or when setup takes another file from it:

```bash
python3 Tools/Android/android_pack.py   # needs mke2fs and xz; writes build/android-pack
```

It runs the whole setup against the original image, notes every file it asks for, and copies those with Android's license
list (`/system/etc/NOTICE.xml.gz`). Raise `PACK_REVISION`, enter the printed size and digest, and upload the new file beside
the old one: published versions of Bifrost still ask for theirs. Publish that release with
`gh release create --latest=false`, so that the update check and the download links keep finding Bifrost itself.

The bundle contains the genuine `libmediandk.so`, its 158-library `DT_NEEDED`
dependency closure (including itself), and ICU data. These libraries load in
an isolated Bionic `media` namespace under `/system/lib64/media`, sharing only
the existing Bionic C/math/dynamic-link libraries. The app namespace can access
`libmediandk.so` through a declared linker namespace link. Its existing
`libandroid`/EGL/GLES/logging adapters continue to serve application calls.
Installation verifies the copied libraries before publishing the root, records
their hashes in the package manifest, and rechecks the files and complete
namespace configuration on launch/probe/reinstall. Enabling, disabling or
changing the media bundle requires a fresh app state; reinstall with the same
`--media-root` to preserve an existing media-enabled installation.

Real `AMediaFormat` allocation, typed fields, copied strings/buffers, format
copy/clear/description and deletion are exercised in the signed APK gate.
No Media NDK replacement functions are supplied. The managed framework's later
[host media checkpoint](ANDROID_RUNTIME_REFERENCE.md#host-media-decoding-2026-10-14)
adds real Codec2 services owned by the Binder realm, host decoding and genuine
ImageReader/native-window output. Temporary Java MediaCodec probes decoded
exact 64x64 AVC/HEVC/VP8/VP9 frames with checked timestamps and EOS; separate
NDK AMediaCodec/native-window probes checked forced-GPU output. These checks
are separate from the signed APK gate's MediaFormat assertions. Provisioning
the Media NDK bundle alone does not create those codec services.

The realm-owned software Gralloc5 allocator and guest mapper are also checked
through AHardwareBuffer and AImageReader CPU pixels (see
[allocation validation](ANDROID_RUNTIME_REFERENCE.md#software-gralloc5-2026-10-13)).
`media.player` and `media.resource_manager` come from the image's real `mediaserver` when it has one (the LineageOS
image doesn't, so `bifrost-media-resource` starts both from the image's libraries), and `media.extractor`
is the image's real daemon; Oddmar's splash video opens through it. Full stream reconfiguration, HDR,
native EGL rendering into an aliased Surface and sustained in-game video playback remain unverified. This is a bounded media
implementation, not arbitrary codec/player/DRM compatibility.

## Package and runtime ownership

The installer snapshots the bounded input, checks archive paths/member types,
verifies every APK with [official apksigner](https://developer.android.com/tools/apksigner),
and requires matching signer certificates, package/version identities and split
dependencies. It rejects duplicate/conflicting native providers and attempts
to replace runtime or adapter libraries. Input is capped at 4 GiB and the
aggregate expanded APK size at 8 GiB, so Play asset packs that unpack past
the input limit still install; one APK inside a bundle stays below 4 GiB, the size of a ZIP32
archive, which is all Android reads. Updates require the same signer identity. Downgrades are refused unless the CLI is given
`--allow-downgrade`; certificate-rotation lineages are not implemented. With APK
Signature Scheme v3.1 key rotation, apksigner labels each signer with an SDK
range; the installer records the signer whose range covers API 35, the one
Android uses (Roblox signs API 33+ with a rotated key). The launcher is AAPT2's
`launchable-activity`, or else the manifest's first enabled MAIN/LAUNCHER
activity or `activity-alias` (AAPT2 omits launchers that only an alias
declares); an alias resolves to its `targetActivity`.

The library defaults to `android-state/` in a checkout and `$XDG_DATA_HOME/bifrost/android` for an installed
Asgard (`~/.local/share/bifrost/android` when XDG data home is unset). `BIFROST_ANDROID_STATE` or `--state-root`
can select another library. The desktop library passes its chosen root to child commands; the package name alone
does not identify the saved data.

- `<state>/<package>/rootfs` holds the installed package, with its signed APKs and extracted assets under
  `/data/app/<package>-<digest>`. The package metadata identifies the code; a verified staging directory is published by rename.
- For managed Activities, `<state>/<package>/managed/rootfs` holds the prepared Android runtime and the persistent
  private app data at `/data/user/0/<package>/`, and the app-specific external data at
  `/storage/emulated/0/Android/data/<package>/`. The temporary session path points to that same managed root; it is not a fresh save.
  APK updates and managed runtime replacement preserve app data; the separate Clear data and Uninstall operations are destructive.
- `<state>/<package>/managed/sessions` contains per-run diagnostics, not game data. See the
  [session ownership and retention details](ANDROID_RUNTIME_REFERENCE.md#managed-apk-launcher-2026-10-08).

Managed apps also get what installd and ART Service provide on a device.
`/data/misc/profiles/{cur/0,ref}/<package>` exist and survive runtime
replacement. The launcher registers the app's code paths with ART
(`LoadedApk.registerAppInfoToArt`, which `systemMain()` otherwise skips), so
ART's ProfileSaver and androidx ProfileInstaller write `primary.prof`.
`Scripts/Android/android_managed.py` runs the image's `profman` and `dex2oat64` under Bifrost, as
[artd](https://android.googlesource.com/platform/art/+/refs/heads/android15-release/artd/artd.cc)
does, and writes `<code>/oat/arm64/base.{odex,vdex,art}`: `speed-profile` with an app image once
a reference profile exists, otherwise `verify` (the image's install filter
without a profile). Before a launch, `dexopt` compiles only when no valid artifacts
exist for the committed reference profile (the first launch, or a changed input below).
Profile merges run after the session ends (`optimize_after_session`), as ART Service's
background dexopt does: `profman` merges the session's current profile into a staged
`primary.prof.next`, and only when it answers kCompile is the app recompiled, with the
previous artifacts set aside; the staged profile and the record are committed after a
successful compile. A failed compile restores the previous code. While it runs the
supervisor holds the package lock and writes its pid to `managed/optimizing.pid`; a
launch that finds the lock busy sends that pid SIGUSR1, which cancels the compile the
same way, and takes the lock. Merging and recompiling before the launch had cost every
start a `profman` run and some starts a 7 s compile (Subway Surfers). `managed/dexopt.json` records the compilation inputs:
verified framework/ART image identity, APK contents and location, boot classpath,
class-loader context, ART properties, compiler filter and reference profile.
Launcher, microG, media routing and unrelated device-property changes (including
`ro.kernel.qemu`) do not invalidate compiled code. Framework image changes remain
conservative invalidations. This follows ART's dependency requirements, especially
the boot classpath; see [ART configuration](https://source.android.com/docs/core/runtime/configure).

Runtime replacement carries matching compiled artifacts forward, verifies their
hashes, and keeps generated `oat/` files outside the immutable package inventory.
Missing or modified artifacts trigger compilation. Older cache records migrate
without compiling only when their original full-runtime key still matches.
Unchanged failures are not retried until a compilation input changes. A failed compile leaves
the app on ART's JIT. Split APK dex is not compiled. SpongeBob (68 MB of dex)
compiles in about 15 s with `verify` and 25 s with a synthetic 5% profile.

An install lock and atomic metadata publication keep failed validation from
replacing the active package. Reinstalling a reordered set is idempotent and
preserves saves. Launch verifies stored package/runtime/adapter hashes before
execution. Every SHA-256 the scripts take goes through `Tools/Android/file_digests.py`,
which reuses a file's digest while its device, inode, size, modification time and change
time are unchanged (`~/.cache/bifrost/file-digests.sqlite`; `BIFROST_FILE_DIGEST_CACHE=0`
hashes everything). Apps running side by side share it without waiting on each other: new digests are written in short
batches, never held in an open transaction for a session. Any write, permission or timestamp change moves the change time,
which an unprivileged process cannot set back, so ordinary modification is still found;
changes outside the kernel's write path (disk corruption, raw device writes) are found
only by a full hash after the cache is deleted. Rehashing about 1.8 GiB of unchanged
runtime and package files was over 2 s of each Subway Surfers launch; its preparation
went from about 5.5 s to 0.3-0.65 s (2026-11-11). This layout uses Bifrost's VFS root; it is not a validated host
security sandbox or a complete Android permission/UID model. The per-app lock keeps a second independent
session for the same package from starting in that library; service processes of that session share its app data.

The guest `bifrost-native` launcher calls `dlopen` through Bionic and supplies a
guest-owned NDK LP64 Activity and callback table. Guest linker64 owns relocation,
constructors, dependency loading and TLS. The API-35 linker configuration uses
an isolated app namespace; APK code resides in its permitted `/data/app` tree.
The pinned runtime's provenance and 4 KiB pages/16 KiB ELF alignment are covered
in [the runtime reference](ANDROID_RUNTIME_REFERENCE.md). This does not establish a complete
API-35 platform implementation.

Before app loading, the guest launcher gives Bionic the packaged library
directory through the pinned `libdl_android` platform entrypoint
`android_update_LD_LIBRARY_PATH`. This makes sibling `DT_NEEDED` libraries
searchable within the isolated process. It is an internal platform API tied to
this runtime, not a public NDK compatibility promise. Bionic's descriptor-path
checks use translated guest `/proc/self/fd` identities and guest-root paths;
the host descriptor with the same number must never decide namespace access.

Guest `libandroid`, `liblog`, `libEGL` and `libGLESv2` adapters resolve explicit
exports into Bifrost's existing thunks. Assembly wrappers preserve AAPCS64
arguments and cache trampoline addresses with acquire/release operations.
Graphics remain behind the [window plugin interface](ANDROID_WINDOW_PLUGINS.md).
The build automatically fetches AOSP Bionic, NativeActivity, window, rectangle,
JNI-type, logging and Media NDK headers at pinned Android-15 repository revisions.
Public ABI declarations come from those headers. Downloaded archives live under
ignored `build/android-dependencies`; bounded extraction accepts regular files
and directories only. Gitiles adds changing archive timestamps, so AOSP pins
cover sorted regular-file names, lengths and contents with SHA-256. Static
upstream zlib archives use their published archive SHA-256. Every cache reuse
is reverified; adapter metadata records source URLs and checksum kinds.

Guest `liblog` formats print/vprint/buffer-print arguments using real Bionic
`vsnprintf`, preserving the ARM64 `va_list` ABI, then sends a fixed string to
the existing stderr bridge. Successful writes return one, as specified by
[Android's logging API](https://developer.android.com/ndk/reference/group/logging).
Formatting is capped at 1023 bytes; buffers share one sink. This does not supply
logd, property-based filtering or the full logging API. Log assertions terminate
through Bionic `abort` rather than reporting success.

`libz.so` is genuine guest ARM64 [zlib 1.3.2](https://zlib.net/), compiled from
the pinned upstream release against the real Bionic library and AOSP headers.
Compression/decompression executes in the guest; no host zlib pointer or
callback ABI crosses this boundary. Its license accompanies the installed DSO.
The managed image instead uses its own `libz.so` (Android's zlib 1.3.0.1). There
the host does the unpacking (`Source/System/Core/Inflate/`), on the stream state
that the guest's library allocated.
Private syscalls `0x100D` (adapter resolution) and `0x100E` (event pump/input
queue) require the Android runtime profile. They are not Android kernel APIs.

## Compatibility boundaries

The native-only path accepts the exact `android.app.NativeActivity` class.
On that path, `JavaVM`, `JNIEnv` and the Java Activity object are null; apps must
avoid JNI. Managed launcher classes instead use the separate ART/framework path.
The native-only launcher invokes startup, window/input, redraw and teardown callbacks.
That path does not implement full Activity lifecycle transitions, resource-table
resolution, Java class loading, DEX execution or Android property services.

`ALooper` is per guest thread, as AOSP's `Looper::getForThread` is:
`ALooper_forThread` returns NULL until the thread calls `ALooper_prepare`,
`pollOnce`/`pollAll` use the calling thread's looper (`ALOOPER_POLL_ERROR`
without one), `addFd` rejects a NULL callback unless the looper allows
non-callback sources, and a callback returning 0 unregisters its fd.
`AChoreographer_getInstance` returns the thread's choreographer, or NULL
without a looper. `postFrameCallback`/`64`/`Delayed` callbacks are one-shot and
run inside the owning thread's poll, at the first display-clock `CLOCK_MONOTONIC`
tick after they fall due (the clock runs at the host display's rate, see the
runtime reference's display events section). They receive that tick as the frame time. Vsync callbacks
with frame-timeline data, refresh-rate callbacks and real display timing are
not implemented. The sensor manager reports a device with no sensors: an
empty list, NULL default sensors, and event queues that never have events.
Enabling a sensor fails with `BAD_VALUE`, and direct channels are not
exported.

Asset file open/read/seek/length/buffer/close work on extracted files, capped
at 64 MiB per asset. Directory enumeration, asset file descriptors and OBB
mounting are not implemented. Graphics and platform exports cover the existing
thunk subset; the adapter route does not establish arbitrary NDK or audio
compatibility. Missing adapter exports fail explicitly.

`--android-services` enables the bounded native service-manager subset described in
[ANDROID_BINDER.md](ANDROID_BINDER.md). That flag alone does not start the managed
framework. The managed launcher separately supplies Activity/Package manager
contracts and limited SurfaceFlinger endpoints; it is not a full Android system.
See [framework service scope](ANDROID_RUNTIME_REFERENCE.md#managed-framework-service-modules-2026-10-09).

Historical native-loading results: the user-provided SpongeBob
5.11.5 set installs successfully: nine signed APKs
and 21 ARM64 libraries. The normal APK runner now launches
`com.clevertap.unity.CleverTapOverrideActivity` through ManagedLauncher.
Its SurfaceView path provides a window and input; this remains a bounded
framework profile rather than a complete Android system. A separate
[installed-app framework probe](../../archive/ANDROID_RUNTIME-history.md#installed-app-creation-checkpoint-2026-10-07)
now reaches the real launcher's `onCreate`, including IL2CPP JNI startup, in
both engines. It exits after creation and does not draw or accept input.
Installation is not game-play compatibility evidence. The earlier native probe
completed loading and process
cleanup for 19/21 libraries under JIT, interpreter and opt-in Tier 2, including
`libmain`, `libil2cpp`, Firebase Analytics/App/AppCheck/Crashlytics and the native
Crashlytics libraries. Unity reaches a missing `libmediandk.so` dependency.
Firebase Messaging finishes `dlopen` but aborts during process exit when probed
directly. Its cause is now traced: App and Messaging both export
`firebase::messaging::ListenerImpl::g_mutex`. Loading Messaging and its App
dependency together makes both constructors register the same mutex address
with `__cxa_atexit`, using distinct DSO handles. The App destructor
`firebase::Mutex::~Mutex` at offset `0x1936a0` destroys it twice; the observed
Bionic state changes from `0x4000` to the destroyed marker `0xffff` before the
second call, matching the [pinned Bionic mutex implementation](https://android.googlesource.com/platform/bionic/+/361ba86734fb2821a6adcfdf775db8abd04e0de0/libc/bionic/pthread_mutex.cpp).
The registrations belong to App (`__dso_handle` at `0x3ddb88`) and
Messaging (`0x139f8`); the shared object resolves to Messaging at `0x140d8`.
These offsets refer to this packaged version, not a general Firebase ABI.

The current SpongeBob 5.12.0 gameplay and remaining WebView/Google Play gaps
are recorded in [its application page](../../Apps/spongebob.md). The earlier
19/21-library result above is a native-load diagnostic, not the current managed
game's compatibility status.

Explicitly loading App first with `RTLD_LOCAL` gives each DSO its own mutex
address and completes Messaging cleanup under JIT, interpreter and opt-in
Tier 2. QEMU reproduces both the double destruction and the clean App-first
exit. This isolates a load-order problem in the standalone probe; it does not
establish the managed game's initialization order or successful JNI startup.
The probe preserves normal Bionic checks and exit handlers. JNI entrypoints are
located, never invoked. Media services, ART and framework startup remain required.
With the explicit App preload, the full 21-library JIT probe completes 20/21
loads and clean exits in the earlier adapter-only checkpoint; Unity remains
blocked on `libmediandk.so` there. With the optional real-media bundle, that
dependency resolves. The guest EGL adapter now exports every EGL function in
Android's `libEGL.map.txt` that has a host equivalent, which covers all of
Unity's EGL and GLES imports. `libandroid.so` now also exports
`ALooper_forThread`, `AChoreographer_*` frame callbacks and the `ASensor*`
API, so every Unity import resolves. With vector `FADDP` implemented (a
Unity constructor runs `faddp v17.2s, v17.2s, v18.2s`), `libunity.so` loads
and exits cleanly under the JIT and the interpreter, and the full probe with
the Firebase App preload loads 21/21 libraries with 21/21 clean exits (JIT,
fresh `android-state/choreo-sensor`). JNI entrypoints are still not invoked.
The local real-media installation uses `android-state/real-media`.

The earlier header checkpoint uses `android-state/bionic-headers`. The updated
launcher installation uses a fresh `android-state/bionic-mutex-final`:

```bash
python3 Scripts/Android/android_package.py --state-root android-state/bionic-mutex-final \
    probe com.tiltingpoint.spongebob --library libFirebaseCppMessaging.so \
    --preload libFirebaseCppApp-13_8_0.so
```

## Verification

```bash
make test-android-package
./Scripts/Testing/run_tests.sh --strict --filter android_service_manager
./Scripts/Testing/run_tests.sh --strict --no-jit --filter android_service_manager
```

The APK gate requires a native Wayland desktop and GPU and provisions the
pinned real-media bundle above. It builds and signs a
base/split NativeActivity fixture with actual AAPT2/API-35 manifest resources
and apksigner. All four JIT/interpreter and built-in/plugin combinations
pass lifecycle, pthread/TLS, split-asset, save persistence, EGL pixel readback
and service-handle invocation checks. The test checks the saved counter after
each launch and again after reinstalling the splits in a different order.
The signed fixture also verifies sibling
dependency loading, mixed integer/FP/string/stack variadic logs, a known CRC,
an independently generated compressed stream and zlib round trips. Its two
libraries pass the standalone loading probe. Ordered preloads and a real guest
exit-handler failure also pass: the latter preserves `LOAD_OK` while failing
the command with guest exit 23. The host tests also cover path
and symlink rejection, input growth bounds, signature tampering, signer mismatch,
version mismatch, downgrade prevention, reordered reinstall, modified installed
code, and native-launcher boundaries. An additional signed managed fixture now tests
ART Activity startup, resource labels, persistent preferences and ordered
Activity.finish teardown over two launches; see the managed launcher guide.
The real Media NDK additionally passes 256 repeated metadata ownership/type
cycles per fixture process in each of those four combinations.
These checks exercise metadata, not Android media services or decoding.
Modified installed media libraries and namespace configuration are rejected
before the emulator can execute.

At the original APK checkpoint the complete Linux regression suite passed 273/273 JIT runs and 266/266
interpreter runs with seven JIT-only skips. The real Bionic bootstrap separately
passes all six fixed/random ASLR and execution-mode configurations.
For the preceding Bionic/header refinement, the full Linux runs initially
rejected two stale fixtures;
after rebuilding, both cases passed in each mode. Aggregate coverage then was
273 passing JIT runs and 266 passing interpreter runs with seven JIT-only skips.

### Steam shortcuts

`asgard steam-target [PACKAGE]` prepares an executable under Asgard's XDG data directory. The launcher offers
the action when the host distribution has `ID=steamos`. The terminal command is also available on other Linux
hosts. The file keeps the selected library, this Asgard installation and its configured emulator; a game uses
`asgard run` in the foreground. Repeating the command reuses its exact file. Asgard refuses symlinked or shared writable paths
for launch targets.

**Add to Steam** in the launcher (`android_steam.add_to_steam`) makes `/tmp/addnonsteamgamefile` and runs `steam` with a
`steam://addnonsteamgame/` link, which starts Steam if it isn't running. Steam doesn't report whether it took the file. Asgard never
reads or edits Steam profiles. Without a `steam` command the launcher shows the steps to
[add the file by hand](../../Players/ANDROID_APK.md#steam-shortcuts).

It is what SteamOS's `steamos-add-to-steam` does, the command behind **Add to Steam** in its file manager. 2.2.4 ran that command, which failed on
a Deck (the maintainer, 2026-12-23): it only takes scripts of type `application/x-shellscript`, and shared-mime-info 2.5.1 calls them
`text/x-shellscript`. Checked against that script: the link is the same. The Steam client
on a desktop PC added the file as "Asgard Library.sh" and deleted `/tmp/addnonsteamgamefile`, and the button in 2.2.5 works on a Deck
(the maintainer, both 2026-12-23).


### HOME and returning to a running app

A managed app's MAIN/HOME Intent, or supported `am start` HOME command, opens
Asgard for its state directory and backgrounds the Activity task. Select
**Return to app** to resume that instance; the CLI equivalent is
`asgard resume PACKAGE`. The pinned Android shell and native `am` client are
provisioned with managed roots. This requires PySide6 or PyQt6 for Asgard and a window
backend supporting task visibility; it does not keep alive an app that exits
after HOME. See the runtime guide for supported command options and the
remaining Java `Runtime.exec`/vfork limitation.
