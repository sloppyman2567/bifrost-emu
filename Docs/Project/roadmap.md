# Roadmap

Source version: **2.0.0**.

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

Before [extending register passing](../Development/JIT.md#planned-codegen-retaining-guest-state-across-regions)
to nested calls, find a game where saving and reloading those registers causes a repeatable slowdown.
Compare CPU time, startup and frame times in the same scene before and after the change.

### 2. Smoother games

Use these measurements to decide which changes are worth making.

- **Frame times.** [Frame tracing](../Development/PROFILING.md) is available. Measure time to first frame, then p50/p95/p99 during comparable gameplay.
  Keep menu transitions, playable ads and steady play separate. Average FPS can hide a hitch.
- **Startup and the disk cache.** Compare cache off, cold and warm using the same build and scene. Some eligible cached blocks
  promote to Carry sooner. The disk copy remains Lean. Add a cache-off control to the [Melon Sandbox launch test](../Development/PERFORMANCE.md#melon-sandbox-startup)
  and investigate the [Android CoreMark replay cost](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid).
  Keep the cache experimental until repeated game runs show where it helps.
- **Recycling costs.** The JIT recycles old chunks and lets other threads publish code between batches. Rebuilding the tables still makes them wait.
  Measure how long the other threads wait before changing the table layout.
- **Ads and shaders.** Measure a gameplay session before, during and after an ad. Track shader work separately from guest CPU stalls.
- **Textures and Vulkan.** Measure ASTC-to-BC7 conversion time and how often the same textures need converting after a restart.
  Where Vulkan presentation goes through a CPU copy, measure what the copy costs.
- **Fast monitors.** Without a matching display rate, 30 or 60 FPS can alternate between different numbers of refreshes at 165 Hz.
  Check the game's supported rates and test at both 60 Hz and the monitor's faster rate.

### 3. A glibc 2.44 rootfs

Move the default Linux guest and the `games` profile from glibc 2.42 to 2.44. This is a guest library update,
not a new host requirement. Android already uses its own linker.

- Let people [set up the rootfs](../Development/ROOTFS.md) in one step without downloading two whole toolchains.
  Show progress, verify the download and keep the working rootfs if an update fails.
- Pin a reproducible AArch64 glibc 2.44 source and verify the download. Try the unmodified release before adding any compatibility patches.
- Check dynamic loading, threads, TLS, the library cache and the `games` profile. Keep test results for fresh installs and upgrades separate.
- Retest both the deprecated built-in Linux linker and `--guest-ld`. Switch the default only after the guest-linker tests
  and representative Linux games pass. Keep the existing linker during the transition.

### 4. Setup and the app library

- Try the whole setup on a fresh machine, including Debian 13.
- Detect SteamOS and offer to guide players through **Add to Steam** in Steam's desktop UI, for Asgard
  or an individual game. Leave shortcut creation to Steam.
- Plan an Asgard update check against published releases. For AppImage installs, verify the download
  and open the installer on request. Show manual update steps for system or source installs.
- Separately, fix the [Steam Deck Game Mode black screen](../Players/SUPPORT.md). Check that games launched
  from Steam can still access the Android library.
- Start the right build of the emulator, and don't let a headless test build replace it.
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

- Retest the [old Azur Lane login report](../Apps/azur-lane.md#remaining-work) before treating it as a current bug.
  The later gameplay report didn't say whether login still stuttered.
- Zenless Zone Zero's models are very low resolution.
- Firefox opens but loads no pages. It hasn't been tried since the Binder fix of November 1.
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
- Linux programs no longer check memory accesses, so a game that follows a wild pointer can corrupt the emulator's memory instead of crashing cleanly. When a
  Linux game crashes strangely, rule that out first.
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
