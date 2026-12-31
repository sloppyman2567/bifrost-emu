# Umamusume: Pretty Derby

Global package: `com.cygames.umamusume` (tested versions 1.35.2, 1.35.5 and 1.36.0).
Status: **playable**, from the user's reports on October 29 and November 1, 2026. The November 1 screenshots show the
title screen, the home screen and a Career story scene on Bifrost 2.0.0-alpha.3. The [JP client](#the-jp-client)
is blocked at the moment. On November 25, 2026 the maintainer reports that 1.35.5 works on
2.0.0-beta.3 with the setting below (a session of 3 min 43 s).

The Global client needs `ro.kernel.qemu` set to 0, or it exits with status 127 before its first screen
(seen again on November 25, 2026, four starts in a row). It is "Android emulator flag" in the app's settings:

```sh
python3 Scripts/Android/asgard.py config com.cygames.umamusume property.ro.kernel.qemu 0
```

On December 31, 2026, 1.36.0 often crashed about 7 seconds after it started on a test build of Bifrost 2.8.0. That was a bug in
Bifrost, and it's fixed: when a process that debugs the game ended, a thread could get an earlier signal again instead of the new one.

## The JP client

Package: `jp.co.cygames.umamusume` (tested version 2.34.0). Status: **blocked** since December 31, 2026 by the
game's device check. On December 29 and 30 the same version was playable: it connected, downloaded its data and played with a new account.

- **The device check:** in October 2026, version 2.32.0 asked Google for a Play Integrity token when it connected and went no further.
  Version 2.34.0 didn't ask at first. That isn't something Bifrost changed: on 2.0.0-rc.2, with the Android image used in October, 2.34.0
  got its data from the server without asking too. On December 31, 2026, the same 2.34.0 did ask, three times within 40 seconds of its start, and
  then showed この端末でのプレイは許可されていません (playing on this device isn't allowed). The game's server most likely turned the check back on. We can't
  be sure, because that was also the first start on Bifrost 2.8.0. Bifrost doesn't bypass or fake the check.
- **Your account:** the message is about the device. If you haven't linked your account, don't uninstall the game or clear its data.
- **Settings:** you don't have to change any. It has no trouble with the emulator flag, because the LineageOS image doesn't set it.
- **Google Play and account linking:** both questions at the start can be put off (キャンセル and 後でする).
- **Frame rate:** both versions of the game start with **Frame rate** at **60 Hz** (since 2.7.0). Matching a 165 Hz monitor, most screens ran at 27.5 FPS
  and some near 55: those are the game's 30 and 60, which don't divide 165 evenly. With 60 Hz the home screen showed 31 FPS on December 30, 2026.
- **Not tried yet:** a race against other players and linking an account.

## Measurements (2026-11-01, 2.0.0-alpha.3)

Read from the screenshots below, in one session with no other app running. These are single readings, not benchmarks.

| Time | Screen | FPS | Frame | RAM (title bar) | Machine CPU / GPU |
|---|---|---|---|---|---|
| 11:05:11 | Title | 30.0 | 89 | 2316 MB | 30% / 8% |
| 11:07:07 | Home, "Connecting" | 0.0 | 2412 | 4312 MB | 10% / 6% |
| 11:14:37 | Career story | 30.0 | 14125 | 4440 MB | 11% / 10% |
| 11:15:05 | Career story | 30.0 | 14970 | 4444 MB | 13% / 10% |
| 11:15:20 | Career story | 30.0 | 15401 | 4445 MB | 11% / 9% |
| 11:15:26 | Career story | 30.0 | 15598 | 4445 MB | 12% / 11% |

- **Frame rate:** the story scenes averaged about 30 FPS (1,473 frames in 49 seconds). That is the game's own frame cap,
  not a limit of the emulator (maintainer's report, 2026-11-07); the machine was mostly idle at the time. The 0.0 FPS
  reading is one moment during "Connecting", so it does not show how long the pause lasted.
- **Memory:** the title bar counts the whole session by PSS ([window stats](../Development/window-stats.md)). It reached about 4.3 GB
  by the home screen and then stayed near 4.4 GB, growing about 5 MB across the story readings.

## Screenshots (2026-11-01)

The window keeps the desktop's shape around the game's portrait area, so the black bars are outside the game. The stats
panel is a separate layer at the top-left of the game's area and covers part of its interface. It is drawn only because
statistics were turned on, and it does not take input.

Title screen:

![Umamusume title screen on Bifrost](../Images/Umamusume-2026-11-01/title.png)

Home screen, connecting:

![Umamusume home screen on Bifrost, showing Connecting](../Images/Umamusume-2026-11-01/home.png)

Career story scene:

![Umamusume Career story scene on Bifrost, first line](../Images/Umamusume-2026-11-01/story-1.png)

![Umamusume Career story scene on Bifrost, second line](../Images/Umamusume-2026-11-01/story-2.png)

![Umamusume Career story scene on Bifrost, during a fade](../Images/Umamusume-2026-11-01/story-3.png)

![Umamusume Career story scene on Bifrost, third line](../Images/Umamusume-2026-11-01/story-4.png)

These still images do not measure frame pacing or long-session stability.

## Remaining work

- Capture a race, training and audio evidence; none of the screenshots shows them. The JP client has no screenshots yet.
- Measure memory over a long session.
