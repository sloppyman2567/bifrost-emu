# Roadmap

Current version: **2.0.0** (December 9, 2026).

This is what's planned next. Nothing here is a promise or a release date. What already changed is in the [changelog](CHANGELOG.md), and older plans
with all their details are in the [archive](archive/roadmap-2026-11-25.md).

## Goals for 2.0

- Run Android games on the real Android 15 runtime, installed and started from the desktop library.
- Run Linux games at a good frame rate. They start from the command line.
- Make mouse, keyboard, touch and gamepads all work properly.
- Don't break programs that already work.

### What's missing

2.0.0 is close, but it isn't production grade:

- Android is still experimental. Some media and system services are missing, and Google services come from microG.
- It's mostly been tested on one AMD desktop. CI only covers Ubuntu 24.04 without a display, and the Steam Deck only in Desktop mode.
- Long sessions need more testing.
- The new JIT work since beta.3 (translating on several threads, Carry and Lean first, fewer flag saves, and Linux programs without the memory check)
  hasn't been measured in a game yet.

## Next release priorities

In this order.

### 1. Less overhead in translated code

Translated code does a lot of extra work around the game's own instructions: loading and storing guest registers, copying vectors, saving flags and
checking memory addresses. In Zenless Zone Zero and Umamusume, loading and storing guest state alone was about a quarter of the translated code's work
([numbers](archive/JIT-history.md#game-profiles-zenless-zone-zero-and-umamusume-2026-11-23)).

- **Flags:** straight-line code no longer saves them before memory accesses. Loops that are one block still save them every pass, and a fault early in
  such a loop can show the previous pass's flags to a signal handler. Fixing both was tried and made CoreMark slower, so it waits for a cheaper design.
- **Loops:** stop reloading values that don't change and storing ones that get overwritten, and align loop bodies. Loops with floating point, vectors
  or calls still keep only four registers. A seventh pin was tried and isn't worth the register: the loops that want it have no room left.
- **Between blocks:** merge blocks that only have one way in, and make jumps and returns cheaper.
- **Vectors:** extracts, bit selects, widening math and multiply-add now work on cached registers in place. Narrowing, saturating,
  rounding and pairwise integer forms, float compares and integer-to-float conversions still copy through scratch registers.
- **Memory checks:** Linux programs skip them now. Android still checks every access, because ART's garbage collector registers pages with userfaultfd;
  protecting those pages on the host instead would let Android skip them too.
- **Interpreter fallbacks:** `ldxp`/`stxp`, `smov`, some narrowing shifts, and whatever else shows up while Android starts.
- **Carry regions:** translate a hot path through several blocks as one, so registers stay loaded along it ([plan](JIT.md#planned-codegen-retaining-guest-state-across-regions)).

It's done when CoreMark, the game-style tests and a real game all run fewer host instructions, with no new bugs and no slower Android start.

### 2. Smoother games

- **Lag inside ads.** Ads load without much stutter, but games lag once the ad itself is running, such as a playable ad. This hasn't been profiled yet, so the
  first step is a frame-time log of one.
- **Frame times.** Nothing records them today, and an average FPS hides hitches. Add a log that can be switched on.
- **Translating new code.** Several threads can do it at once now, and new code gets Carry only once it's hot. No game's loading time has been measured with
  either.
- **Keeping translations.** Turn the disk cache on by default once a game shows a gain. A full code cache now recycles its oldest chunks;
  hot blocks in them are still translated again, so keep those when it's cheap to tell them apart.
- **Recycling costs.** Retiring old blocks is sliced and holds the table lock about 0.4 ms at a time. The one long stop is the rebuild of
  the side tables, which runs when they have doubled and holds the exclusive table lock about 0.23 us per live block (60 ms at 262,000),
  with every thread that publishes or looks a block up waiting. In an Arknights run a whole round stopped every thread, audio included, for
  312 ms. Making the rebuild unnecessary (tables that need no rebasing, perhaps per code chunk) is the next step.
- **Textures.** A faster ASTC to BC7 encoder, and a cache that survives a restart.
- **Vulkan frames.** Every frame is copied through the CPU. Share buffers with the GPU instead (dma-buf).
- **Shaders.** Not measured yet.
- **30 and 60 FPS games on fast monitors.** The display runs at the monitor's rate. A steady 30 or 60 FPS doesn't divide into
  165 Hz, so frames alternate between five and six refreshes, or two and three. Phones switch the screen to a rate the game's
  frame rate divides into; do the same, and let a game ask for a rate. Until then, Frame rate at 60 Hz keeps such a game exact.

It's done when load times and frame times (median, p95 and p99) of a few games are measured and better.

### 3. A glibc 2.44 rootfs

The rootfs has glibc 2.42, from Arm's GNU toolchain 15.2. The next version should have 2.44, which came out in July 2026.

- **Where to get it.** Arm had no newer toolchain on November 25, 2026. Ubuntu 26.10 has 2.44 for arm64, and so does Debian experimental; building it ourselves is
  the other option. Either way the download has to be pinned and checked like the others.
- **The built-in linker.** It fills in fields of glibc's internal `_rtld_global_ro`, and where they are depends on the glibc version. It has to learn 2.44's layout,
  unless `--guest-ld` is the default by then.
- **System calls.** glibc 2.43 added `mseal` and `openat2`. Bifrost's `mseal` reports success without sealing anything, and its `openat2` ignores the `resolve` field.
- **Configuration.** 2.44 reads `/etc/tunables.conf` through `ldconfig`, so check that Bifrost's own `ld.so.cache` still works.
- **Existing installs.** Updating must replace the old libraries cleanly. The `games` profile's Debian packages were built for an older glibc and should keep working.

It's done when the dynamic linking, threads and TLS tests and the Linux games pass on 2.44 with both linkers, on a fresh install and on an update.

### 4. Setup and the app library

- Try the whole setup on a fresh machine, including Debian 13.
- Fix the black screen in Game Mode on the Steam Deck, and add a shortcut that starts a game directly.
- Start the right build of the emulator, and don't let a headless test build replace it.
- Test install, play, settings, stop and start again, with longer sessions and several apps at once.

### 5. Ads, WebView and windows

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

- Make `--guest-ld` the default. Neverball needs `libudev.so.1` in the `games` profile, and vkQuake crashes at start.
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
- Fedora, openSUSE and Alpine have had little or no testing ([support](SUPPORT.md)).

## Games that don't work

24 games have been tried and 19 are playable (15 of 19 on Android, 4 of 5 on Linux); see [What has been run](COMPATIBILITY.md).

- **Roblox** logs in and joins a game, then the server disconnects it after about three minutes with error 304 ("missing or corrupted files"). The cause isn't known. It
  probably isn't Google attestation: Roblox doesn't use it by default, and the games tried in Sober work fine. Sober runs the Android build of Roblox too, without
  translating between CPU types, and provides what it asks for itself.
- **TrickCal** is stopped by its own anti-cheat.
- **Umamusume (Japan)** stops at a device integrity check. The Global version works.
- **Angry Birds Space** and other apps with only 32-bit or x86 code can't start.

## Not planned

- Linux games in the desktop library.
- Exporting or importing saves from the library.
- Getting around anti-cheat or device integrity checks.
- Every APK, or every Android version.
- 32-bit ARM or x86 programs.
