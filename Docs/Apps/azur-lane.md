# Azur Lane

Package: `com.YoStarEN.AzurLane` (installed package version 9.3.7).
Status: **playable**, online, from the user's report on November 1, 2026: home screen, story, campaign map, formation
and a finished battle, with working audio and pause/resume. It still starts on the LineageOS image (2026-12-01), which
brought one crash on a first launch; see [known problems](#known-problems).

## Measurements (2026-11-01, 2.0.0-alpha.3)

![Azur Lane home screen on Bifrost, at 60 FPS with the window statistics showing](../Images/AzurLane-2026-11-01/home.png)

- **Frame rate:** 60 FPS at 16.7 ms on the home screen above, and about 59 FPS on average over a five-minute session
  (from the window title's frame counter). This is the game's screens around a battle, not the fight itself.
- **Memory:** the screenshot's `RAM 3349/33567 MB` and `3.3 GB` are the whole session by PSS, with the game's own
  window statistics. A separate `smaps_rollup` snapshot of another session, 15 minutes in, read 3.21 GiB: the game
  2,603 MiB, Google services 455 MiB and the broker and services 224 MiB. JIT code was 386 MiB of the game's share, and
  it used 562 MiB of VRAM. Memory across screens varied by about 4%; a long session has not been measured.

## Screenshots (2026-10-14)

From Bifrost 2.0.0-alpha.1.

Loading after the update check:

![Azur Lane loading screen on Bifrost](../Images/AzurLane-2026-10-14/loading.png)

Title/login screen:

![Azur Lane title and login screen on Bifrost](../Images/AzurLane-2026-10-14/login.png)

These still images do not measure frame pacing or long-session stability.

## Known problems

- **One crash on a first launch (2026-12-01).** The first launch after the install died in Unity's surface setup: the
  game's own code read a null address (`fault_addr=0x0`, `pc=0x735f9287a4`) before its crash handler was installed, so
  the process ended with signal 11. Three later launches reached the title screen and the game played, so it is not
  reproduced. The LineageOS image's `ro.build.fingerprint` is 96 characters, too long for Bionic's property API, so an
  identity SDK reading it gets an error, as it would on a device running that GSI; Bifrost reports the image's own
  value. That is a candidate, not a proven cause (see the
  [runtime reference](../Development/Android/ANDROID_RUNTIME_REFERENCE.md#the-images-build-fingerprint-2026-12-01)). Set
  `BIFROST_CRASH_BT=1` to have the next one name the library and offset.

## Remaining work

The October 15 trace exposed `display.getWifiDisplayStatus` throwing during
Unity's `MediaRouter` construction. The no-adapter Wi-Fi display contract and
connected local audio/router services now let that constructor complete;
the follow-up trace contains successful calls and no framework-service throws.
Byte PMULL and CRC instruction fallbacks were also removed from FrostJIT;
see the [implementation and measurement limits](../../External/frostjit/Docs/archive/JIT-history.md#azur-lane-polynomial-instructions-2026-10-15).
The bounded runs and CPU profiles do not establish a matched before/after FPS
improvement.

- Re-check the UI stutters reported in the delayed login scene on October 14
  (input/service, rendering, ART and JIT costs); the playable report does not
  say whether they remain.
- Toasts no longer end apps (`notification.enqueueToast` is implemented since
  October 21). The maintainer reports (2026-11-23, no capture or log kept) that
  Google sign-in through microG works; the failure path that exited the app was
  not re-run.
- Capture the fight itself and resize evidence; WebView pointer, focus and scroll
  interaction are still partial (see the roadmap).

See the [runtime checkpoint](../archive/ANDROID_RUNTIME-history.md#azur-lane-interaction-checkpoint-2026-10-14),
[generated-code audit](../../External/frostjit/Docs/archive/JIT-history.md#azur-lane-generated-code-audit-2026-10-14)
and [next-release priorities](../Project/roadmap.md#next-release-priorities).
