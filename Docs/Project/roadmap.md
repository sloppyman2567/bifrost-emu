# Roadmap

Source version: **2.6.0**.

What we want to work on next. Nothing here is a promise or a release date. What already changed is in the [changelog](CHANGELOG.md), and older plans
are in the [archive](../archive/roadmap-2026-11-25.md).

## Where Bifrost is now

Most of the Android games we've tried are playable, and they keep their saves. Ads work, Google sign-in works in several games, and you can play with
a mouse, a keyboard, a touchscreen or a gamepad. Linux games run too; you start those from the command line.
[See every game we've tried](../Players/COMPATIBILITY.md).

### What's missing

- Some phone features are missing, such as the camera, GPS, motion sensors and sound effects like equalizers. Google services come from microG, so a game that asks Google to
  vouch for the device can refuse to run.
- Almost all play testing has been on one PC with an AMD card. Azur Lane and the window stats also work on an
  NVIDIA card. We need more reports from NVIDIA and Intel cards. Updating Bifrost works in the Steam Deck's Game Mode, but Subway
  Surfers is the only game recorded there.
- Google's ad library takes Asgard for an emulator, so a game can get Google's test ads instead of real ones. It goes by the name of the Android
  build, which **Appear as** doesn't change.

## What's next

### Smoother games

- **Pauses while something loads.** Umamusume stopped for about 2 seconds while it built its home screen. Files unpack faster since 2.3.0, so
  measure it again, then look at what's left. [Frame tracing](../Development/PROFILING.md) shows which frames were late.
- **JIT quick start.** It's on by default now. Play more games with it, time more launches in Umamusume, and see how much it still adds
  with the JIT disk cache on.
- **JIT regions.** They help code made of many small functions, and script engines too now. A program that runs a lot of new code for a second
  or two takes 2% to 4% longer with them, and two attempts to lower that gained nothing. Record a busy place in Zenless Zone Zero with them on and off,
  then decide on a default.
- **Memory and vector math.** Waydroid is still about twice as fast at allocating memory and was 1.4 to 2 times as fast at some vector and matrix math
  ([results](../Development/PERFORMANCE.md#android-binaries-on-bifrost-and-waydroid)). Vector math has become faster since, so measure that again.
- **Vulkan games.** They draw straight on their window since 2.3.0. Play longer sessions that way, also on the Steam Deck and on NVIDIA and Intel
  cards, and try ray tracing in a real game.
- **Fast monitors.** A phone switches its screen to a rate that fits the game. Bifrost doesn't, so a 60 FPS game can look uneven at 144 or 165 Hz.
  Setting **Frame rate** to `60 Hz` helps until then.
- **Missed input in Melon Sandbox.** The game can stop reading input for a moment while its ads load. An
  [optional Android boot image](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#optional-uri-boot-image) may fix it; try it with real ads.
- **Locks.** Taking a free lock is three to four times as fast since 2.4.0. Measure what that gives Zenless Zone Zero, which spent 4% to 10% of its
  main thread's time on locks in busy places.
- **Short loops.** Since 2.4.0 a short loop that runs for long checks only on every second pass whether its thread has to stop. Measure what that gives
  Zenless Zone Zero, where the thread that feeds the graphics card spends about a quarter of its time in such loops.

### More games

- Zenless Zone Zero: find a way to draw its picture at full size.
- Firefox and YouTube: try narrow windows and longer sessions, and signing in to YouTube.
- Try more game engines, with resizing and pausing.

### Setup and the app library

- Go through the whole setup on fresh machines: Debian 13, Fedora, openSUSE and Alpine have had little or no testing
  ([support](../Players/SUPPORT.md)).
- Try the **Graphics card** setting on a PC that has two. We've only been able to test it with one.
- Try more games in Steam Deck Game Mode, and the library's gamepad layout on a real Deck.
- Run several apps at once for a long time.

### Windows and web pages

- Web pages inside apps: selecting and pasting text, the on-screen candidate window, scrolling, and sign-in pages that hand control back to the app.
- On KDE Wayland, change the display scale, minimise and rotate while a game runs, and check that its layers still line up.
- Notifications can be clicked since 2.6.0, and only games keep the screen on by themselves. Both have only been tried on KDE: try GNOME, Xfce and
  the Steam Deck.
- On X11, the desktop waits for the app's picture while you drag a window's edge. Only KDE has been checked; try GNOME and Xfce.
- Video layers larger than 4096 pixels are skipped, which a 5K display can reach.

## Later

### Android

- Settings screens and network discovery.
- A notification's own picture isn't shown yet, and you can't type a reply in it. One that an app marks as ongoing, such as a download
  that is still running, isn't shown at all, and neither is one from a service in another process.
- A window to choose a folder, which Firefox needs to change where downloads go.
- Alarms and jobs that survive a restart, and a question for each permission other than notifications.
- More of Bionic and Android's linker namespaces.
- Audio effects, video playback to a Surface, and longer media sessions.
- Lower memory use.

### Controllers and keyboards

- Try the new rumble in more games and on more controllers. It works in Subway Surfers.
- Back paddles, button remapping, and scrolling with the right stick in cursor mode.
- Try the triggers in more Unity games (they work in Zenless Zone Zero), and test with a plain Xbox-style pad.
- Gamepads in Linux games, keyboard layouts and held keys.

### Linux games

- New [Linux rootfs installs](../Development/ROOTFS.md#installing-one) use glibc 2.44. Check more Linux games on it.
- Repeat the `--guest-ld` checks. In the last ones, Neverball missed `libudev.so.1`, which `--setup-rootfs --for` can add now, and vkQuake
  crashed before its stack fix and wasn't tried again. Both [play fine](../Players/COMPATIBILITY.md) otherwise.
- Doom 3's frame pacing.
- Some of your PC's sound and graphics functions that Linux libraries expect are missing. FluidSynth doesn't start because of one in ALSA.
- Starting a child process can wait up to 3 seconds while other threads map memory (`test_fork_lock_contention` fails because of this).
- A Linux program only has the top byte of an address ignored after it turns tagged addresses on, where arm64 Linux always ignores it. One that uses tags
  without asking crashes here, and its signal handler sees the tag.
- A program with a single thread that waits on a futex without a timeout returns at once instead of blocking, so such a
  wait burns a CPU core until the value changes.
- While a program has a second thread, an outside signal such as an alarm doesn't interrupt a futex wait. If every
  thread is waiting, the signal isn't handled until a wait ends.

### The JIT and testing

- FrostJIT's own runner is about 8% slower than Bifrost on the same CoreMark file. Find out why.
- Keeping values in registers across more calls. We built and measured a first version, and it gained too little to keep, so it's set aside.
- Linux programs, and Android apps since 2.2.0, no longer check most memory accesses, so a game that follows a wild pointer can corrupt the emulator's
  memory instead of crashing cleanly. When a game crashes strangely, rule that out first.
- Run the full tests on an AVX-512 machine, and more games on RDNA 4.
- After a header change, a host test can time out once while it rebuilds the headless library inside its own time limit.

## Not planned

- Linux games in the desktop library.
- Exporting or importing saves from the library.
- Turning the JIT disk cache on for every app. It helps games start, but takes up to 1 GB for each one, so you choose.
- Getting around anti-cheat or device integrity checks.
- Every APK, or every Android version.
- 32-bit ARM or x86 programs.
