# What has been run

**19 Android games recorded (2026-11-29): 15 playable** on bifrost-emu. Zenless Zone Zero and Solar Smash are **flaky**
(they have been played, but a session can crash) and **2 are blocked** (Roblox, TrickCal). Of the Linux games, **4 of 5 are playable**;
Teeworlds only reaches its menu. Umamusume counts once, through its Global client; its JP client is blocked. Apps such
as YouTube and Firefox are not counted.

This page keeps the notes for every program: versions, dates, frame rates and known problems. The machine-readable status
of the Android apps is in [`Scripts/Android/compatibility.json`](../Scripts/Android/compatibility.json), and the pages in
[`Apps/`](Apps/) have more detail for some of them.

"User-confirmed" and "user-reported" mean the user played it on Bifrost, not that every feature has an automated test or a
recorded capture. A passing build or a launch is not gameplay.

On 2026-11-25 (2.0.0-beta.3) the user played SpongeBob, Battle Cats, Subway Surfers, Geometry Dash Lite, Melon Sandbox, Hungry Shark
World, Oddmar and Family Island and reports no crashes. Their session logs put the window at about 5 to 7 seconds after launch on a warm
start. Ads work, and the playable ads some networks show lag but no longer break the game; which networks were seen is not recorded.
The frame rates are single readings from the stats overlay.

| Program | Kind | Status |
|---|---|---|
| [SpongeBob – Krusty Cook-Off 5.12.0](Apps/spongebob.md) | Android, Unity/IL2CPP | User-confirmed cooking levels, reaching level 16 at about 60 FPS (2026-11-01), outfits and menus at native resolution. Both age choices reach the lobby (adult age user-confirmed 2026-11-25). Later that day, on the same install: a level 4 finish and the next level captured at 41 and 60 FPS, with no crash reported. |
| [Azur Lane 9.3.7](Apps/azur-lane.md) | Android, Unity/IL2CPP | User-reported playable online through a finished battle, with audio and pause/resume (2026-11-01). Home screen captured at 60 FPS. Google sign-in through microG works (user-reported 2026-11-23). |
| [Arknights 37.7.41](Apps/arknights.md) | Android, Unity/IL2CPP | User-reported playable: Google sign-in through microG (also reported working 2026-11-23) and a battle at about 60 FPS (2026-11-03). |
| The Battle Cats 15.7.0 | Android | User-reported playable and stable (2026-11-25): a battle captured at 30 FPS. |
| [Umamusume: Pretty Derby](Apps/umamusume.md) | Android, Unity | Global 1.35.5: user-reported working with the Android emulator flag off (2026-11-25; with it on the game exits at once). 1.35.2: user-reported playable, title, home and Career story captured at 30 FPS, the game's own frame cap (2026-11-01). JP 2.32.0: blocked by the game's device integrity check when it connects. |
| Subway Surfers 3.71.10 | Android, Unity/IL2CPP | User-reported playable and stable (2026-11-25): a run captured at 58 FPS. Ads work (3.70.3, 2026-10-29). On a Steam Deck in Desktop mode (2026-11-08): 20 to 40 FPS, mostly 30 to 40, stable with stutters and a hot CPU, about 30 W. |
| Geometry Dash Lite 2.2.148 | Android, Cocos2d-x | User-reported playable and stable (2026-11-25): a level captured at 165 FPS. Ads were only somewhat stable on 2026-10-29. A resize after the first frame leaves the screen laid out for the old size until the next scene, so it keeps the shape it opened at by default. |
| Melon Sandbox 38.666.2 | Android, Unity/IL2CPP | User-reported playable and stable (2026-11-25): the sandbox captured at 60 FPS. Starting is slow: the window opens about as fast as in other games, but rendering began about 18 s after launch on a second start (6 to 12 s in the others) and the main menu ran at about 24 FPS while the game was still loading. The cause is not known. |
| Zenless Zone Zero 3.3.0 | Android, Unity/IL2CPP, Vulkan | Flaky: one session crashed at login on 2026-11-29 (ART's garbage-collector suspend check went unhandled) and a 25-minute session the same day did not. Earlier: user-confirmed gameplay in the city (2026-11-06) and story scenes (2026-11-08), with very low-resolution textures and heavy lag (roughly 4 to 30 FPS on the overlay on 2026-11-06, 29 to 30 FPS in story scenes on 2026-11-08; the long loading screen is 0 to 2 FPS). Its ASTC textures are converted to BC7 on the CPU, which costs CPU while they load. Maximizing the window freezes its progress bar. Google sign-in through microG works (user-reported 2026-11-23). |
| Doki Doki Literature Club 1.3.11.1 | Android, Ren'Py (SDL2, GLES) | User-confirmed play into the story (2026-11-06). The audio popped at every buffer boundary until the AAudio write path was fixed (user-confirmed clean 2026-11-08), and resizing the window blacks out images while text still draws (Ren'Py deletes its textures on an Android resize; the app opens with Window set to "Keep the app's shape", which avoids it, user-confirmed 2026-11-08). |
| Hungry Shark Evolution 14.5.0, Hungry Shark World 8.2.6 | Android | User-reported stable gameplay (2026-11-06). Hungry Shark World again on 2026-11-25 (an 11 minute session, captured at 60 FPS), and the user reports it now connects the Google account through Play Games. It fills a 21:9 window (3440x1384) and looks right there (user-reported 2026-11-25). |
| YouTube 21.42.247 | Android | Home screen, search and video playback seen (2026-10-28); not reported as fully working. |
| [Oddmar](Apps/oddmar.md) | Android, Unity/IL2CPP | User-confirmed gameplay (2026-11-08, first level) and very stable (2026-11-25): a level played on the boar captured at 164 FPS. |
| Family Island 2026370.1.94765 | Android, Defold | User-reported stable play on 2.0.0-beta.2 (2026-11-14): home island, the Torch Island map and the Beaver Grove screen captured at about 27 to 47 FPS on the overlay while other programs loaded the machine; one session, no longer run recorded. User-reported stable again on 2026-11-25, but the one capture shows the game asking to be updated (at 888 FPS, uncapped), so island play on that day is not recorded. A resize after the first frame leaves the screen laid out for the old size until the next scene, so it keeps the shape it opened at by default. |
| Epic Battle Simulator 1.9.40 | Android | User-reported playable at about 30 FPS during gameplay (2026-11-27). |
| Solar Smash 2.7.5 | Android | Flaky: on 2026-11-29 three sessions crashed 30 to 75 seconds after starting, while its ad SDKs were starting up (a fault inside Android's runtime while it walked a thread's stack; the cause isn't found yet), one quit by itself after 46 seconds, and four others ran 4 to 10 minutes. Earlier: user-reported playable at about 60 FPS (2026-11-27), with erratic frame times. Maximising the window while pressing Play in the menu can freeze it indefinitely. |
| Goat Simulator Free 2.21.2 | Android, Unreal Engine 4, OpenGL ES | User-confirmed play on 2.0.0-rc.2 (2026-11-29): the picture fills the window and touch works. Before the SurfaceView buffer fixes it drew in the bottom-left corner. |
| Uptodown | Android | Draws its home list, then asks for all-files access, which Bifrost cannot grant. |
| Roblox, TrickCal | Android | Blocked: Roblox logs in and joins a game, then the server disconnects it after about 170 seconds with error 304 ("missing or corrupted files", 2026-10-19). The cause isn't known. It probably isn't Google attestation, which Roblox doesn't use by default: the games the maintainer tried work fine in Sober, which also runs the Android build of Roblox, on the same CPU type, and provides what it asks for itself. TrickCal's own anti-cheat stops it. |
| [Neverball 1.6.0](Apps/neverball.md) | Linux, SDL2/GL | User-confirmed stable gameplay, replays, menus and fonts. |
| [Minecraft Weekend](Apps/minecraft-weekend.md) | Linux, SDL2/GL voxel game | User-confirmed stable gameplay; chunk rendering can lag. |
| [vkQuake 1.33.1](Apps/vkquake.md) | Linux, Vulkan | User-confirmed gameplay and menus. No texture corruption seen on LibreQuake data (2026-11-04); Quake's own data not retested. |
| [Doom 3 (dhewm3)](Apps/doom3.md) | Linux, SDL2/GL | User-reported extended gameplay with audio and animation; mostly sustained 60 FPS in the demo, even in heavy scenes (2026-11-01, not instrumented); the full game is not covered by that report. |
| Teeworlds | Linux, SDL2/GL | Reaches its rendering menu with sound initialized. |
| BusyBox, ToyBox | Linux CLI | Covered by the regression suite. |
| CoreMark | Linux benchmark | CRC-validated runs through `Scripts/Bench/run_benchmarks.py`. |
