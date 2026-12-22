# Roadmap

Source version: **2.2.0**.

This is what's planned next. Nothing here is a promise or a release date. What already changed is in the [changelog](CHANGELOG.md), and older plans
with all their details are in the [archive](../archive/roadmap-2026-11-25.md).

## Goals for 2.0

- Run Android games on the real Android 15 runtime, installed and started from the desktop library.
- Run Linux games at a good frame rate. They start from the command line.
- Make mouse, keyboard, touch and gamepads all work properly.
- Don't break programs that already work.

### What's missing

- Android is still experimental. Some media and system services are missing, and Google services come from microG.
- Most gameplay testing has been on one AMD desktop. CI covers Ubuntu 24.04 without a display; Steam Deck Game Mode still needs verification.
- Test more games through longer sessions, including a return to gameplay after ads and a restart with saves intact.

## Next release priorities

### 1. FrostJIT: first pass complete

FrostJIT now keeps more values in host registers across loop iterations and branches, skips redundant flag saves
and reuses address registers in some NEON loops without skipping memory checks. See [what got faster](../Development/PERFORMANCE.md).

**Check deferred register writes in games.** Carry can skip intermediate writes across a direct call
and its proven return. Compare the same Subway Surfers scene with and without this change. Check
frame times, compile time and spills before letting more values stay live across calls.

Before [extending register passing](../../External/frostjit/Docs/JIT.md#planned-codegen-retaining-guest-state-across-regions)
to nested calls, find a game where saving and reloading those registers causes a repeatable slowdown.
Compare CPU time, startup and frame times in the same scene before and after the change.

### 2. Smoother games

Use these measurements to decide which changes are worth making.

- **Frame times.** [Frame tracing](../Development/PROFILING.md) is available. Measure time to first frame, then p50/p95/p99 during comparable gameplay.
  Keep menu transitions, playable ads and steady play separate. Average FPS can hide a hitch.
- **Startup and the disk cache.** Compare cache off, cold and warm using the same build and scene. Saving now
  happens on a background thread, and loaded code is compiled again once it is hot; neither has been measured in a game. Add a cache-off control to the [Melon Sandbox launch test](../Development/PERFORMANCE.md#melon-sandbox-startup)
  and investigate the [Android CoreMark replay cost](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid).
  Keep the cache experimental until repeated game runs show where it helps.
- **Recycling costs.** The JIT recycles old chunks and lets other threads publish code between batches. Rebuilding the tables still makes them wait.
  Measure how long the other threads wait before changing the table layout.
- **Input stalls in Melon Sandbox.** [Google Mobile Ads decodes URIs on the main thread](../archive/ANDROID_RUNTIME-history.md#melon-sandbox-input-stalls-2026-12-17)
  while Unity keeps drawing. Compare the [optional URI boot image](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#optional-uri-boot-image)
  with stock Android during live ad initialization. Measure input polling gaps on fresh launches
  and after warmup before deciding whether to enable it by default.
- **Ads and shaders.** Measure a gameplay session before, during and after an ad. Track shader work separately from guest CPU stalls.
- **Textures and Vulkan.** Measure ASTC-to-BC7 conversion time and how often the same textures need converting after a restart.
  Where Vulkan presentation goes through a CPU copy, measure what the copy costs.
- **Fast monitors.** Without a matching display rate, 30 or 60 FPS can alternate between different numbers of refreshes at 165 Hz.
  Check the game's supported rates and test at both 60 Hz and the monitor's faster rate.

### 3. A glibc 2.44 rootfs

New [Linux rootfs installs](../Development/ROOTFS.md#installing-one) default to small, pinned glibc 2.44 and musl packages.
Linux dynamic binaries run their own linker by default; `--native-ld` remains a troubleshooting override.
Existing named rootfs profiles and Android are unchanged.

- Check representative Linux games on the new default and continue testing the built-in fallback while supported.

### 4. Setup and the app library

- Asgard can [prepare a Steam shortcut](../Players/ANDROID_APK.md#steam-shortcuts) on SteamOS for the library
  or an individual game. Players still add it in Steam Desktop.
- Asgard [checks published releases](../Players/INSTALL.md#update). A per-user AppImage install can verify the download
  and open the installer on request; system and source installs get manual update steps.
- The source installer warns when a reused build is stale or when the terminal would run a different copy.
- Still open: try the whole setup on a fresh machine, including Debian 13. Verify that a headless test build
  can't replace the emulator Asgard launches.
- Try a game in Steam Deck [Game Mode](../Players/SUPPORT.md). The only report is a black screen on November 8, with no log, and a lot
  has changed since. If it still happens, save the log and fix it. Check that games launched from Steam can still access the
  Android library.
- Test install, play, settings, stop and start again, with longer sessions and several apps at once.

### 5. Ads, WebView and windows

The [Solar Smash banner trace](../archive/ANDROID_RUNTIME-history.md#solar-smash-banner-memory-2026-12-15)
found that the ad SDK held on to detached WebViews. The maintainer reports the SDK issue is fixed;
no follow-up run has confirmed it.

- Use the SDKs' test ads to check banner replacement, rewarded ads and the return to gameplay.
- Check clicks, scrolling, text input and links that return from the browser to the app.
- On a live KDE Wayland desktop, change the display scale and check that game layers still line up.
  Check that games pause when minimised, rotate correctly and open maximised without shifting.
- Check software Canvas redraws after a resize separately from GPU-rendered games.
- Retest narrow YouTube windows and paused videos scrolled partly or fully out of view.
- Check video layers above the 4096-pixel limit on a 5K display. Bifrost currently skips those layers.

### 6. More games

- Zenless Zone Zero's models are very low resolution.
- Firefox opens web pages, but it has only been tried in short sessions. One restored tab stayed black once, and we don't know
  why yet. Try videos, signing in and longer sessions.
- Try more engines, with sound, saves, resizing and pausing.

## Everything else

### Android

- An Android app can hang while it quits: after `System.exit`, its process and window stay until it is killed. The app's own exit
  code is what waits (an Android app's `exit_group` ends the process at once), and what it waits for isn't known yet.

- Settings screens and network discovery.
- Clicking a notification on the desktop, its buttons, and dismissing it there don't reach the app yet, a notification's own icon isn't shown,
  and a notification posted by a service in another process isn't shown at all.
- Alarms and jobs that survive a restart, and a question for each permission other than notifications.
- More of Bionic and Android's linker namespaces.
- Audio effects, video playback to a Surface, and longer media sessions.
- Lower memory use.
- Solar Smash can quit with ART's `Runtime aborting` after the ad's video decoder fails to allocate a buffer (seen
  once). Its trace names a binder pool thread that read `BR_TRANSACTION_COMPLETE` where its loop does not accept it;
  our binder driver is the likely source of that stray command, and nothing in the media layer is involved. The
  emulator writes the host stack of any abort to `/tmp/bifrost-abort-<pid>.log`, which is where to start when one
  is caught; an empty file means that process never aborted.

### Input

- Rumble, back paddles, button remapping, and scrolling with the right stick in cursor mode.
- Test with a plain Xbox-style pad and in Game Mode.
- Gamepads in Linux games, keyboard layouts and held keys.

### WebView text input and external pages

- Text selection, paste and the on-screen candidate window in web pages.
- Sign-in pages that hand control back to the app.

### Linux games: linker, rootfs and performance

- Repeat the `--guest-ld` game checks on the current `games` profile. A November 1 run of Neverball missed
  `libudev.so.1`; vkQuake crashed before its stack fix and the guest-linker run wasn't repeated afterward.
  Those checkpoints do not override [working gameplay reports](../Players/COMPATIBILITY.md) under the default linker.
- Doom 3's frame pacing and save games.
- Starting a child process can wait up to 3 seconds while other threads map memory (`test_fork_lock_contention` fails because of this).
- Linux programs, and Android apps since 2.2.0, no longer check most memory accesses, so a game that follows a wild pointer can corrupt the emulator's
  memory instead of crashing cleanly. When a game crashes strangely, rule that out first.
- A Linux program only has the top byte of an address ignored after it turns tagged addresses on, where arm64 Linux always ignores it. One that uses tags
  without asking crashes here, and its signal handler sees the tag.
- A program with a single thread that waits on a futex without a timeout returns at once instead of blocking, so such a
  wait burns a CPU core until the value changes.
- While a program has a second thread, an outside signal such as an alarm doesn't interrupt a futex wait. If every
  thread is waiting, the signal isn't handled until a wait ends.
- Memory a program shares with its forked child (anonymous `MAP_SHARED`) isn't shared: what the child writes stays in
  the child.

### JIT code layout

- Move the register-passing and vector-cache state out of `FrostJIT.hpp` the way the pre-scan tables went, and pull the four pre-scans that
  are still inline out of `translate_block`.
- The CPU core (FrostJIT, the interpreter and guest memory) has its own repository,
  `https://github.com/sloppyman2567/FrostJIT`, so Machcompat can use it without all of Bifrost. Bifrost keeps it at
  `External/frostjit/` as a git subtree on the `frostjit` remote. Pull core changes with
  `git subtree pull --prefix=External/frostjit frostjit main`, and push changes made in Bifrost with
  `git subtree push --prefix=External/frostjit frostjit main`.

### Testing

- Run the full tests on an AVX-512 machine, and more games on RDNA 4.
- After a header change, a host test can time out once while it rebuilds the headless library inside its own time limit.
- Fedora, openSUSE and Alpine have had little or no testing ([support](../Players/SUPPORT.md)).

## Game compatibility

[What has been run](../Players/COMPATIBILITY.md) holds the current game list and version-specific results. Keep compatibility
ratings there and in Asgard's data rather than copying them into this plan.

## Not planned

- Linux games in the desktop library.
- Exporting or importing saves from the library.
- Getting around anti-cheat or device integrity checks.
- Every APK, or every Android version.
- 32-bit ARM or x86 programs.
