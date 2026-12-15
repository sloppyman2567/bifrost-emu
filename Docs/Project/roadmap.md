# Roadmap

Current version: **2.0.0** (December 9, 2026).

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

In this order.

### 1. Less overhead in translated code

Translated code does a lot of extra work around the game's own instructions: loading and storing guest registers, copying vectors, saving flags and
checking memory addresses. In Zenless Zone Zero and Umamusume, loading and storing guest state alone was about a quarter of the translated code's work
([numbers](../archive/JIT-history.md#game-profiles-zenless-zone-zero-and-umamusume-2026-11-23)).

- **Flags:** eligible pinned single-thread countdowns no longer save flags every pass. Extend this to other loop shapes without losing
  the flags a fault or exit must report.
- **Loops:** stop reloading values that don't change and storing ones that get overwritten, and align loop bodies. Loops with floating point, vectors
  or calls still keep only four registers. Simple integer loops can now keep up to nine, including three read-only values.
- **Between blocks:** merge blocks that only have one way in, and make jumps and returns cheaper.
- **Vectors:** extracts, bit selects, widening math and multiply-add now work on cached registers in place. Narrowing, saturating,
  rounding and pairwise integer forms, float compares and integer-to-float conversions still copy through scratch registers.
- **Memory checks:** Linux programs skip them now. Android still checks every access, because ART's garbage collector registers pages with userfaultfd;
  protecting those pages on the host instead would let Android skip them too.
- **Interpreter fallbacks:** `ldxp`/`stxp`, `smov`, some narrowing shifts, and whatever else shows up while Android starts.
- **Carry regions.** Measure register passing on hot side exits and across direct calls and returns in games before extending it to nested calls ([plan](../Development/JIT.md#planned-codegen-retaining-guest-state-across-regions)).

It's done when CoreMark, the game-style tests and a real game all run fewer host instructions, with no new bugs and no slower Android start.

### 2. Smoother games

- **Frame times.** [Frame tracing](../Development/PROFILING.md) is available. Measure time to first frame, then p50/p95/p99 during comparable gameplay.
  Keep menu transitions, playable ads and steady play separate. Average FPS can hide a hitch.
- **Startup and the disk cache.** Compare cache off, cold and warm using the same build and scene. Some eligible cached blocks
  promote to Carry sooner. The disk copy remains Lean. Add a cache-off control to the [Melon Sandbox launch test](../Development/PERFORMANCE.md#melon-sandbox-startup)
  and investigate the [Android CoreMark replay cost](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid).
  Keep the cache experimental until repeated game runs show where it helps.
- **Recycling costs.** The JIT recycles old chunks and lets other threads publish code between batches. Rebuilding the tables still makes them wait.
  Check whether assigning tables to their code chunks can remove that work.
- **Ads and shaders.** Measure a gameplay session before, during and after an ad. Track shader work separately from guest CPU stalls.
- **Textures and Vulkan.** Improve ASTC-to-BC7 conversion and test a texture cache that survives restarts. Where Vulkan presentation
  goes through a CPU copy, measure buffer sharing with the GPU before changing the path.
- **Fast monitors.** Without a matching display rate, 30 or 60 FPS can alternate between different numbers of refreshes at 165 Hz.
  Check the game's supported rates and test at both 60 Hz and the monitor's faster rate.

It's done when the same scenes load faster or hitch less over repeated runs, with no new failures or slower startup elsewhere.

### 3. A glibc 2.44 rootfs

The default guest rootfs and the `games` profile still use glibc 2.42. A 2.44 host or a passing static guest test
doesn't update the guest libraries. The built-in Linux linker is deprecated; `--guest-ld` uses the rootfs's own linker,
but the default hasn't switched. Android already uses its own linker.

- Pin a reproducible AArch64 glibc 2.44 source and verify the download. Try the unmodified release before adding any compatibility patches.
- Check dynamic loading, threads, TLS, the library cache and the `games` profile. Keep test results for fresh installs and upgrades separate.
- Retest both Linux linkers while the built-in linker is still available. Switch the default only after the guest-linker tests
  and representative Linux games pass. Keep the existing linker during the transition.

### 4. Setup and the app library

- Try the whole setup on a fresh machine, including Debian 13.
- Fix the black screen in Game Mode on the Steam Deck, and add a shortcut that starts a game directly.
- Start the right build of the emulator, and don't let a headless test build replace it.
- Test install, play, settings, stop and start again, with longer sessions and several apps at once.

### 5. Ads, WebView and windows

- Compare [Solar Smash banner cleanup](../archive/ANDROID_RUNTIME-history.md#solar-smash-banner-memory-2026-12-15)
  with stock Android. Match the game and WebView versions, window size and ad network. Check whether the ad sessions
  end when a banner is replaced and whether the renderer releases its buffers after returning to the menu.
- Clicks, scrolling and text input inside WebView pages, and links that return from the browser to the app.
- SpongeBob's ad that gets stuck, and rewarded ads with the SDKs' own test ads.
- YouTube keeps its landscape layout when the window gets narrow.
- Check that a minimised game really pauses on KWin and other Wayland desktops.
- Check rotation in Umamusume, and opening maximised in Geometry Dash Lite and Family Island.
- A paused video scrolled out of view comes back blank until you press play. One scrolled partly off keeps its old size.
- A video layer more than 4096 pixels wide or tall, as full screen on a 5K display, isn't shown. It used to close the app. Showing it needs the host to convert
  and present larger regions.
- WebView processes use 350 to 450 MiB each and sometimes don't stop when they should (Battle Cats).

### 6. More games

- Azur Lane's login screen is slow to react.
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
