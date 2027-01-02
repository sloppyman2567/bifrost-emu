# Asgard developer reference

To install or play a game, use the [APK guide](../../Players/ANDROID_APK.md).

[Setup](#setup-and-use) · [Commands](#the-asgard-command) · [Settings](#per-app-settings) · [Desktop library](#desktop-library) · [Package internals](#package-and-runtime-ownership) · [Tests](#verification)

Old results, measurements and the reasons behind many details are in the [archived long version](../../archive/ANDROID_APK_REFERENCE-2027-01-02.md).

## Setup and use

`make provision-asgard` does everything from a fresh clone: it downloads about 550 MB of pinned files, builds and installs.

```bash
make provision-asgard PREFIX=$HOME/.local       # for your user, no root needed
asgard --help                                   # with ~/.local/bin on PATH

sudo make install-asgard                        # or system-wide, under $(PREFIX), default /usr/local
make android-provision                          # the building alone (nothing is installed)
```

Running it again is safe: each step keeps what it has already checked. `bifrost-emu` itself is built with `make` and installed with `make install`. For Debian and Ubuntu
there are [packages](../../Players/INSTALL.md#debian-and-ubuntu-packages).

**What you need:** Python 3.12, Clang and LLD, `debugfs`, a JDK with `java`, `javac` and `keytool`, and PyQt6 or PySide6 for the library. `make deps` installs them with apt, dnf,
zypper or pacman. Tools outside `PATH` are found too (`Scripts/Setup/find-host-tools.sh`, `BIFROST_TOOL_DIRS`). Without an SDL3 package, `make bootstrap` builds one into
`Tools/sdl3`.

**Downloads** go to `NAME.part` first, continue after an interruption, and count only once the SHA-256 matches. They stay in `~/.cache/bifrost/android-media` (the installer) or
`build/android-media-source` (a checkout). Android's files come as [one pack](#the-android-pack), or else from the whole LineageOS image.

**Updates.** The library looks for a new release every two hours (`watch_updates`; `updates/automatic=false` turns it off). It can download the installer for an AppImage install.
Other installs get instructions. If an update makes the Android files unusable, the install makes them again by itself (`--replace-obsolete`). Asgard warns once when it runs with
another `bifrost-emu` than it was installed for (`BIFROST_NO_PAIRING_WARNING=1`).

The steps of `make android-provision`, to run by hand:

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

To install and run an app from the checkout:

```bash
python3 Scripts/Android/android_package.py install /path/to/package.apkm
python3 Scripts/Android/android_package.py run org.example.package
python3 Scripts/Android/android_package.py probe org.example.package --library libunity.so   # only load a library

make android-window-plugin                      # the window backend as a plugin
python3 Scripts/Android/android_package.py run org.example.package \
    --android-window-plugin build/release-sdl1-gl1/plugins/android-window-sdl.so
```

`probe` loads each ARM64 library in a process of its own and runs its constructors, but not `JNI_OnLoad`. `--preload` loads others first, and `--timeout` takes 1 to 300 seconds.

`bifrost-emu PATH.apk` hands the file to Asgard. It looks for `asgard.py` in `$BIFROST_ASGARD`, next to the executable, in `<executable dir>/../share/bifrost/asgard`, in
`$XDG_DATA_HOME/bifrost/asgard`, and under `/usr/local/share` and `/usr/share`.

### The `asgard` command

From a checkout it's `python3 Scripts/Android/asgard.py`. `asgard COMMAND --help` lists a command's options. A package name, part of one, or an app's title is enough to name an app.

| Command | What it does |
|---|---|
| `install` | Install an `.apk`, `.apkm`, `.apks` or `.xapk`, and `.obb` data files. |
| `run` | Run an app in the foreground (an APK file is installed first). |
| `start` | Start apps in the background. |
| `list` (`apps`) | Installed apps and what each is doing. |
| `status` | Whether an app is running. |
| `stop` | Stop an app, also one that is still starting. `--wait` returns once it has stopped, `--json` prints its session. |
| `resume` | Bring a backgrounded app back. |
| `logs` | The end of an app's session log. |
| `config` | Show or change an app's [settings](#per-app-settings). |
| `uninstall` | Remove an app with its code and all its data. |
| `clear-data` | Reset an app's saves and settings ([what goes](#uninstall-and-reset)). |
| `setup` | Download and build what a checkout lacks (`--check` lists it). |
| `launcher` | Open the desktop app library. |
| `stats` | The [time played](#time-played). |
| `benchmark` | Show and compare [recordings](#benchmarks). |
| `desktop` | Put installed apps in the desktop's application menu, or take them out. |
| `steam-target` | Make a file that Steam can add as a [shortcut](#steam-shortcuts). |
| `refresh-icons` | Read the icons of apps installed by an older version. |
| `compat` | What is known to work, from the compatibility records. |
| `google` | [Google accounts](#google-account): `sign-in`, `settings`, `accounts`, `remove`, `games-profile`. |
| `realm` | The shared service process: `start`, `status`, `stop [--force]`, `restart [--force]`. |
| `probe` | Load an app's native libraries without starting it. |

`--debug CHANNELS` before the command turns on traces: audio, binder, dynlink, fault, frame, futex, input, media, mmap, poll, process, thunk, x11 or all.

### Installing Asgard

`Scripts/Setup/install-asgard.py` copies what Asgard needs at run time, about 1 GiB, so it works without the source tree.

```bash
./Scripts/Setup/install-asgard.py              # for your user: ~/.local/share/bifrost/asgard, ~/.local/bin/asgard
sudo make install install-asgard               # or system-wide, under $(PREFIX) (default /usr/local)
./Scripts/Setup/install-asgard.py --dry-run    # after updating the checkout: what would change
./Scripts/Setup/install-asgard.py              # copy only the files that differ
./Scripts/Setup/install-asgard.py --uninstall  # or: sudo make uninstall-asgard
```

- It checks first that everything is there and current, and names the command that adds what's missing. An installed framework is never changed at run time.
- Only files that differ are copied, each one replaced as a whole, so running sessions keep theirs. `--verify` compares contents too. The marker `.asgard-install` says
  `complete: false` until the end.
- App data is in `~/.local/share/bifrost/android` (or `android-state/` for a checkout). `BIFROST_ANDROID_STATE` or `--state-root` chooses another folder.

**Installing an app.** `run FILE` skips the installation if the same file (by SHA-256) is already installed. Updates and reinstalls keep data and settings. An older version needs
`--allow-downgrade` (`-d`); its saves aren't converted.

### Setting up from the library, and `asgard setup`

`Scripts/Android/android_provisioning.py` names the steps and checks each result. A step also counts as missing when its sources have changed since. `asgard setup` runs the missing ones, and the library
offers **Set up…** for it. An installed copy can't build, so it says to install again. `test_android_provisioning.py` keeps the list in step with the Makefile and `install-asgard.py`.

If the window doesn't open, `open failed (-38)` in the log means that SDL3 is missing. An SDL error about no display means that there is no desktop, such as over SSH.

## Uninstall and reset

```bash
asgard uninstall org.example.package    # code, runtime copies and all data
asgard clear-data org.example.package   # saves and settings only
```

Both ask first; scripts pass `--yes`. They refuse while the app runs, and for system apps such as microG.

- `uninstall` deletes the app's folder and frees its uid. Google accounts stay.
- `clear-data` empties the app's data, its ART profiles, `Android/data`, `Android/media` and its Keystore keys. It keeps the code, OBB files, other shared storage and the
  `data-backup-*` folders. Symlinks are removed, never followed.

**OBB files** (`android_obb.py`) go to `storage/emulated/0/Android/obb/PKG`. A bundle brings its own. A separate one needs the name `main` or `patch`, a version and the package, and the app must be
installed and closed. A new one replaces the old one of its kind. Mounting an OBB isn't implemented.

## Per-app settings

```bash
asgard config org.example.package                 # list every setting
asgard config org.example.package network offline # set one
asgard config org.example.package --reset         # all back to defaults
```

They're saved in the app's `launcher-settings.json` and apply at its next start, from the terminal and the library alike. An unset one follows the default.

| Setting | Values | Effect |
|---|---|---|
| `window_stats` | `on`, `off` | Statistics over the game. Off by default. |
| `window_stats_mode` | `minimal`, `normal`, `overlay` (or `1`, `2`, `3`) | Title only, title and overlay (default), or overlay only. See [window stats](../window-stats.md). |
| `back_key` | `escape`, `backspace`, `delete`, `f1`, `f2`, `f12`, `none` | The key for Back. |
| `enter_key` | `enter`, `dpad_center`, `button_a` | What Enter sends outside a text field, for games with their own cursor. |
| `wheel` | `auto`, `scroll`, `zoom`, `drag` | The mouse wheel. `auto` scrolls in apps and zooms in games, `drag` moves one finger. Ctrl does the other one of scroll and zoom. |
| `controller` | `auto`, `gamepad`, `cursor` | A gamepad for apps that only take touch: Start and Select together turn a [touch cursor](ANDROID_RUNTIME_REFERENCE.md#touch-cursor) on, never, or from the start. |
| `window_mode` | `resizable`, `keep` | `keep` gives the app a fixed panel, for games that draw wrongly after a resize. See [window shape](ANDROID_RUNTIME_REFERENCE.md#window-shape). |
| `resolution` | `window`, `720`, `1080`, `1440`, `2160` | The short side that the app draws at, scaled to the window. A bigger one is sharper and costs more. |
| `rotation` | `keep`, `reshape` | When an app with a fixed shape turns: turn it inside the window, or reshape the window. |
| `frame_rate` | `display`, `60` | The app's refresh rate: your monitor's, up to 240 Hz, or 60 Hz. See [fast monitors](#frames-on-a-fast-monitor). |
| `graphics_card` | `auto`, `dedicated`, `integrated` | Which card to use on a PC with two. |
| `graphics_api` | `auto`, `opengl` | `opengl` hides Vulkan. An app made only for Vulkan then doesn't start. |
| `amd_etc2` | `on`, `off` | Decode ETC2 and ASTC textures on the graphics card where it can't read them (OpenGL ES on AMD, ETC2 for Vulkan on any card). On by default. |
| `phone` | `own`, `s24-ultra` | The phone that the app is told it runs on. The build fingerprint stays the image's. |
| `gpu_name` | any text up to 255 bytes | The graphics card's name that the app sees. Only the name changes. Online games may have rules against it. |
| `jit_disk_cache` | `default`, `on`, `off`, `verify` | Keep translated code between launches, in `~/.cache/bifrost/jit/<package>`. |
| `jit_disk_cache_mb` | `default`, `128` to `4096` | The most that this app's cache may use (1024 by default). All apps together stay within **Library menu → Disk cache limit…**, 8 GiB. |
| `jit_carry`, `jit_regions`, `jit_quick_start` | `default`, `on`, `off` | The JIT's [tiers](../../../External/frostjit/Docs/JIT.md#tiers). Regions are off by default, the others on. |
| `bionic_time` | `stock`, `inverse-v1` | [Time conversion](ANDROID_RUNTIME_REFERENCE.md#managed-time-conversion). |
| `network` | `auto`, `offline` | `offline` leaves only loopback, and Android reports no network. |
| `google_account` | `on`, `off` | Whether the app may use your [Google account](#google-account). It can then probably read the saved sign-in. |
| `clipboard` | `on`, `off` | Share copied text and pictures with the desktop while the app has the focus. On by default. |
| `notifications` | `ask`, `allow`, `block` | [Notifications](ANDROID_RUNTIME_REFERENCE.md#desktop-notifications) on the desktop. The app can't change an answer that is saved. |
| `run_in_background` | `on`, `off` | Keep the app and its sound running while its window is minimised or covered. It uses as much power as in front. |
| `menu_entry` | `on`, `off` | An entry in the desktop's [application menu](#menu-entries). |
| `property.NAME` | text up to 91 bytes | An Android property for this app. |

- **Order:** a command-line option or environment variable, then the saved setting, then the app's default in `compatibility.json`, then Bifrost's. Each setting's variable is in
  `android_settings.py`, such as `BIFROST_ANDROID_BACK_KEY`, `BIFROST_ANDROID_ENTER_KEY` and `BIFROST_ANDROID_CONTROLLER`.
- **Defaults for an app** are the `settings` of its entry in `Scripts/Android/compatibility.json`. `asgard config APP` marks them.
- **Properties** win over the image and over the `phone` setting. Setting `ro.product.model` (or `brand`, `manufacturer`, `device`, `name`) also sets the partitions' copies.
  A change rebuilds the app's runtime at the next start and keeps its data. Never edit `adb_debug.prop` by hand.
- **Keys that never reach the app:** F9 ([benchmark](#benchmarks)), F10 (statistics) and F11 (fullscreen).
- **In the library** the settings are on the tabs General, Performance, Compatibility and Benchmarks. **Copy from another app** takes over another app's device and card name.

### Frames on a fast monitor

A game that draws once per refresh runs at 165 FPS on a 165 Hz monitor. A game that limits itself to 60 or 30 FPS runs evenly only if the rate divides by its limit: 60, 120, 180 and 240 Hz do, 144, 165 and
200 Hz don't. At 165 Hz a 60 FPS game settles at 55. Set `frame_rate` to `60` there. Matching the monitor to the game is on the [roadmap](../../Project/roadmap.md#whats-next).

### Time played

```bash
asgard stats                                   # every app, the most played first, with today and the last 7 days
asgard stats APP                               # one app: also its average and longest session, first and last played
asgard stats --json                            # the numbers, in seconds, with the time of each day
```

Time counts while the app is in front, loading included. `session.json` is saved at least once a minute. `android_playtime.collect` adds finished sessions to `STATE/.playtime/PACKAGE.json`, which
survives clearing data and uninstalling. Sessions from before 2.7.0 also count their time in the background.

### Benchmarks

**F9** starts and ends a recording; on a controller, hold **Select** and click the **right stick**. It ends by itself after 30 minutes or when the window closes, and a crash loses only the last five seconds. The
file goes to `benchmarks/` in the app's folder (`BIFROST_BENCHMARK_DIR` without a launcher).

```bash
asgard benchmark                               # apps that have recordings
asgard benchmark APP                           # its recordings, numbered
asgard benchmark APP 3                         # everything about one
asgard benchmark APP --compare 1-3 4-6         # two groups side by side; a Bifrost version names all of its recordings
asgard benchmark APP --json                    # the files' contents, every frame time included
```

- Frame times are the gaps between frames on the screen. Time in a hidden window doesn't count.
- "1% low" is the frame rate that 1% of the frames fall to or below, as in MangoHud. Look at the longest frame for freezes.
- "CPU a frame" still shows a difference when both runs are at the game's limit.
- A comparison says better or worse only with two runs or more on each side that don't overlap, and names what else was different.
- **Shift+F9** records a [profile](../PROFILING.md#profile-a-game), which says what held slow frames up. `asgard start --profile APP` records the start. Comparisons leave profiles out.

## Compatibility status

`asgard compat` shows what has been seen of each app, from `Scripts/Android/compatibility.json`. Give it a package or an `.apk` for the details. The states are `playable` (a person played it), `works` (an app that
isn't a game, used by a person), `starts` (not confirmed beyond that), `flaky` (crashes too often) and `blocked` (the app ends itself, for example after an integrity check). Change an entry only after a new
observation, and don't claim more than it showed.

## Desktop library

`asgard launcher` opens the library. It has two layouts, which the library menu (**Alt+L**) switches. Settings are in Qt's `Asgard/Library`.

- **Desktop:** a grid of cards with a compatibility pill, the last session and the time played. Arrow keys move, Enter starts or stops, and files dropped on the window are installed one by one.
- **Gamepad:** one row of large tiles, full screen. Steam's Game Mode uses it by default, and `asgard launcher --fullscreen` opens either layout full screen.

It refreshes every 1.5 seconds while it's focused or an app starts or stops, every 10 seconds otherwise, and not while minimised.

**After a failed run** the card says so in red, and the drawer has **Copy report**. `explain_ending` decides from the session and its log; `android_crash.py` reads Java errors, and its `CAUSES` has the words for
people. Ad and Play services errors never count as the cause. A report has the app, the system, the graphics cards, changed device names and the trace, without names, addresses or long tokens.

**Apps that can't run:** one with native code but none for ARM64 is refused (`EXIT_UNSUPPORTED_ABI`, 3). One whose Play licence check fails ends by itself; Bifrost doesn't fake that answer.

**Icons.** An adaptive icon is put together from its two layers as Android does. If that isn't possible, the densest bitmap is used. `refresh-icons` reads them again after a change of `ICON_VERSION`.

**Log.** `<state>/.asgard/launcher.log` has each command, each notice and a crash's traceback. Attach it to a bug report.

### Gamepad

`android_gamepad.py` reads pads through SDL3 and turns them into key presses for the widget with the focus.

| Button | In the library | In settings |
|---|---|---|
| D-pad, left stick | Move | Up and Down choose a row, Left and Right change its value |
| A | Start, stop or press | Switch or press |
| B | Back | Cancel |
| X | Change the sort order | |
| Y | The app's menu | Restore the defaults |
| LB, RB | Jump a page | Change the tab |
| Select | The last session | |
| Start | The library menu | Save |

- In the gamepad layout nothing opens in a window of its own. Menus, questions and settings are drawn inside the library (sheets), because a popup takes the keys away from the pad.
- Each press runs in a timer of its own (`connect`): what it opens can run an event loop, and the timer that reads the pad would stop.
- Only a library in front reacts, and a button that is still held when it comes back is ignored until it's released.
- On SteamOS a shortcut needs a **gamepad** controller layout. Steam's on-screen keyboard (STEAM + X) types into text fields.

**If a pad doesn't work,** the library's header says whether one is connected. `python3 Scripts/Android/android_gamepad.py` shows every press, and `BIFROST_GAMEPAD_DEBUG=1 asgard launcher` what the library does with it.
`BIFROST_NO_GAMEPAD=1` turns pads off.

### Menu entries

Each app has a desktop entry, `asgard-PACKAGE.desktop`, so that system monitors and notifications show its name and icon. It's hidden from the menu (`NoDisplay=true`) unless `menu_entry` is on.

- `asgard desktop --default on` shows apps without a choice of their own, `--default off` hides them. `asgard desktop --remove` takes all entries away.
- Only the default state folder makes entries. `ASGARD_DESKTOP_ENTRIES=0` turns that off. Entries of other programs are left alone.
- A game keeps the screen on while it runs in front. Another app does so only while it asks for it.

### Steam shortcuts

`asgard steam-target [PACKAGE]` makes a program file for the library or a game. **Add to Steam** in the library sends Steam a `steam://addnonsteamgame/` link, as SteamOS's own tool does. Steam doesn't say whether it
worked. Without a `steam` command the library shows how to [add the file by hand](../../Players/ANDROID_APK.md#steam-shortcuts). Asgard never changes Steam's files.

### HOME and returning to a running app

An app that goes to the home screen opens Asgard and waits in the background. **Return to app** or `asgard resume PACKAGE` brings it back. An app that quits by itself isn't kept alive. See
[the runtime reference](ANDROID_RUNTIME_REFERENCE.md#android-home-and-asgard).

## Google account

Experimental: some apps and Google services may not work with it. **Google account…** in the library, or `asgard google sign-in`, opens microG's window with Google's own page. You sign in once, and each app gets the account
only after you turn it on:

```bash
asgard config APP google_account on
```

Apps without it get a cancelled answer when they ask. Turning it off removes the sign-in and microG's data from the app's folder. The saved sign-in isn't encrypted: a copy of the state folder carries it, and an app with access can
probably read it, so allow only apps you trust. How it works is in [the runtime reference](ANDROID_RUNTIME_REFERENCE.md#google-accounts-and-sign-in).

## Optional real Media NDK bundle

Native-only apps can use the image's real `libmediandk.so`:

```bash
python3 Tools/Android/android_media.py
python3 Scripts/Android/android_package.py --state-root android-state/real-media \
    install /path/to/package.apkm --media-root build/android-media
```

It loads in a linker namespace of its own. Adding, removing or changing it needs a fresh state folder. The bundle alone brings no decoders; managed apps get those from the
[realm's services](ANDROID_RUNTIME_REFERENCE.md#host-media-decoding).

#### The Android pack

The pack is the pinned LineageOS image with only the files that setup takes from it, as a compressed ext4 image with the same paths. `android_media.py` pins its size and SHA-256. It has a GitHub release of its own,
`android-15-files`, for all versions of Bifrost. Make a new one when the image changes or setup takes another file from it:

```bash
python3 Tools/Android/android_pack.py   # needs mke2fs and xz; writes build/android-pack
```

It runs the whole setup against the original image and copies the files that were asked for, with Android's license list. Raise `PACK_REVISION`, enter the printed size and digest, and upload the file beside the old one, because
published versions still ask for theirs. Publish that release with `gh release create --latest=false`, so that the update check keeps finding Bifrost itself.

## Package and runtime ownership

**Checks at installation.** Every APK is verified with [apksigner](https://developer.android.com/tools/apksigner). All splits must have the same signer, package and version. Updates need the same signer. Limits: 4 GiB for the file, 8 GiB
unpacked. Files that would replace the runtime's own libraries are refused. With rotated keys the signer for API 35 counts.

**Folders:**

- `<state>/<package>/rootfs`: the installed APKs and libraries, under `/data/app/<package>-<digest>`. Old versions are deleted.
- `<state>/<package>/managed/rootfs`: the app's Android runtime and its data, in `/data/user/0/<package>` and `/storage/emulated/0/Android/data/<package>`. Updates keep the data.
- `<state>/<package>/managed/sessions`: [logs](ANDROID_RUNTIME_REFERENCE.md#managed-apk-launcher), no game data.

**Compiled Java code.** `android_managed.py` runs the image's `profman` and `dex2oat64`. Before a launch it compiles only if no valid result is there. After a session ART's profile is merged, and the app is compiled again if that's worth
it. A launch cancels that with SIGUSR1. `managed/dexopt.json` records the inputs: the image, the APKs, the class path, the filter and the profile. A failed compile leaves the app to ART's JIT. Dex in splits isn't compiled.

**Digests.** Launches check the hashes of the package and the runtime. `Tools/Android/file_digests.py` remembers a file's digest while its inode, size and times are unchanged (`BIFROST_FILE_DIGEST_CACHE=0` hashes all).

This layout isn't a security sandbox; see the [security model](../../Project/SECURITY.md).

**Native adapters.** `libandroid`, `liblog`, `libEGL` and `libGLESv2` for guests are small libraries that lead to Bifrost's thunks. They use the private system calls `0x100D` (find a function) and `0x100E` (window and input). `build-android-adapters.py`
(`make android-runtime-adapters`) fetches AOSP's headers at pinned revisions. Log lines are cut at 1,023 bytes. Native-only apps get a guest build of [zlib](https://zlib.net/); in the managed image the host does the unpacking (`Source/System/Core/Inflate/`).

## Launch paths

- **Managed:** most apps. ART and the framework run the app's Activity ([launcher](ANDROID_RUNTIME_REFERENCE.md#managed-apk-launcher)).
- **Native only:** an app whose Activity is exactly `android.app.NativeActivity` and has no Java needs. Bionic loads its library without ART.

## Compatibility boundaries

On the native-only path `JavaVM`, `JNIEnv` and the Activity object are null, and there are no resources, DEX or property service. Assets are read from unpacked files, up to 64 MiB each. Folder lists, asset descriptors and mounted OBB files aren't
implemented.

Each thread has its own `ALooper`, as in AOSP. `AChoreographer` callbacks run once, in that thread's poll, at the display clock's next tick. Vsync callbacks with timelines aren't implemented. The sensor list is empty.

`--android-services` starts only the native service manager ([Binder](ANDROID_BINDER.md)). Early results of `probe` are in [the history](../../archive/ANDROID_RUNTIME-history.md#native-library-loading-results-october-2026).

## Host file limits

The emulator raises its own limit of open files to the hard limit at the start, so `ulimit -n` isn't needed.

## Verification

```bash
make test-android-package
./Scripts/Testing/run_tests.sh --strict --filter android_service_manager
./Scripts/Testing/run_tests.sh --strict --no-jit --filter android_service_manager
```

The package test needs a Wayland desktop and a graphics card. It builds and signs small apps and checks installation, signatures, lifecycles, saves, drawing and threads in both engines. It doesn't show whether a game is playable.
