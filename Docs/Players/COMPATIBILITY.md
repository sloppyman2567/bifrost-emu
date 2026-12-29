# What has been run

**24 Android games recorded (2026-12-25): 21 playable** on bifrost-emu. Animal Revolt Battle Simulator **starts**, and
**2 are blocked** (Roblox, TrickCal).
Of the Linux games, **4 of 5 are playable**; Teeworlds only reaches its menu. Umamusume counts once, through its Global
client; its JP client is blocked. Apps such as YouTube and Firefox are not counted.

The app library and `asgard compat` read the Android statuses from
[`Scripts/Android/compatibility.json`](../../Scripts/Android/compatibility.json), and [`Apps/`](../Apps/) has longer pages for some games.

"Maintainer-confirmed" and "maintainer-reported" mean Bifrost's maintainer played it. How well a game runs depends on your PC: "good performance" is what the maintainer saw on their own desktop PC.

**Found a game or app that works?** Comment on [the pinned issue on GitHub](https://github.com/sloppyman2567/bifrost-emu/issues/9) with a short description of how it runs,
and a picture or a video if you can. Its version and your graphics card help too. Hide your name, player ID and email address before you post.

| Program | Kind | Status |
|---|---|---|
| [SpongeBob – Krusty Cook-Off 5.12.0](../Apps/spongebob.md) | Android, Unity/IL2CPP | Maintainer-confirmed play to level 16 with good performance; both age choices reach the lobby. |
| [Azur Lane 9.3.7](../Apps/azur-lane.md) | Android, Unity/IL2CPP | Maintainer-reported playable online through a finished battle with good performance, sound and Google sign-in. On the LineageOS image its first launch after install crashed once before 2.0.0; the likely cause is fixed and it hasn't happened again. |
| [Arknights 37.7.41](../Apps/arknights.md) | Android, Unity/IL2CPP | Maintainer-reported playable: a battle with good performance, and Google sign-in works. |
| The Battle Cats 15.7.0 | Android | Maintainer-reported playable and stable, with good performance. The game limits itself to 30 FPS. |
| [Umamusume: Pretty Derby](../Apps/umamusume.md) | Android, Unity | Global 1.35.5: maintainer-reported playable with good performance; the game limits itself to 30 FPS. Set Android emulator flag to Off (with it on, the game closes at start). JP 2.32.0: blocked by the game's device integrity check. |
| Subway Surfers 3.72.10 | Android, Unity/IL2CPP | Maintainer-reported playable and stable, with very good performance; ads work. On a Steam Deck in Desktop mode it runs well too, in landscape across the 16:10 screen with no black bars, a little stretched at that shape. It works in Game Mode as well. The JIT disk cache is on for this game unless you turn it off; it can take up to 1 GB. |
| World of Tanks Blitz 11.22.0.925 | Android, OpenGL ES | Maintainer-confirmed gameplay, stable: connected to a server and won a battle, with no graphical errors. It needs 2.2.2 or newer; older versions close at the opening screen. |
| Geometry Dash Lite 2.2.148 | Android, Cocos2d-x | Maintainer-reported playable and stable, with very good performance. It keeps the shape it opened at, because a later resize keeps the old layout until the next scene. |
| Melon Sandbox 38.666.2 | Android, Unity/IL2CPP | Maintainer-reported playable and stable, with good performance. Startup can be slow. In offline tests, the first frame took about 17 seconds with an empty JIT disk cache and 13 seconds with a populated one. |
| Zenless Zone Zero 3.4.0 | Android, Unity/IL2CPP, Vulkan | Maintainer-reported playable and stable. Performance can be good, but it depends on your PC, and we've only run it on an AMD card. The city, puzzles and battles work. Use 2.4.0 or newer and turn on the JIT disk cache: there are few hitches once it has filled up. The game needs Vulkan, so don't set **Graphics** to OpenGL only. The picture is blurry on graphics cards the game doesn't know; it's notably sharper with [**Graphics card name**](ANDROID_APK.md#per-app-settings) set to `Adreno (TM) 750`. |
| Honkai: Star Rail 4.8.0 | Android, Unity/IL2CPP, OpenGL ES | Maintainer-reported playable: battles work, with good performance. That depends on your PC, and we've only run it on an AMD card. Tested with 2.3.0. |
| Fate/Grand Order (English) 2.96.1 | Android, Unity, OpenGL ES | Maintainer-reported playable: the game data downloads, and a battle with a training golem works. Tested with 2.4.0. |
| Plants vs. Zombies FREE 3.19.0 | Android, Cocos2d-x, OpenGL ES | Maintainer-reported playable, and works fine. Use 2.4.1 or newer: older versions ignore clicks and touches in this game. |
| Doki Doki Literature Club 1.3.11.1 | Android, Ren'Py (SDL2, GLES) | Maintainer-confirmed play into the story, with clean sound. It keeps the shape it opened at, because resizing turns images black (the game's own resize code). |
| Hungry Shark Evolution 14.5.0, Hungry Shark World 8.2.6 | Android | Maintainer-reported stable gameplay in both. Hungry Shark World has good performance, signs in to Google Play Games, keeps its progress and mostly gets through ads without trouble. |
| Firefox 159.0 | Android | Works, as the maintainer reports. Web pages open and scroll in short sessions. Downloads, picking a picture to upload, and copying and pasting pictures work. Videos play, and signing in to a Google account works. So do notifications, such as the pause button of a video. |
| YouTube 21.42.247 | Android | Shows the home screen, searches and plays video; not confirmed as fully working. |
| [Oddmar](../Apps/oddmar.md) | Android, Unity/IL2CPP | Maintainer-confirmed gameplay, very stable, with very good performance. |
| Family Island 2026440.1.95596 | Android, Defold | Maintainer-reported playable: stable and smooth. Performance depends on your PC. It keeps the shape it opened at, because a later resize keeps the old layout until the next scene. |
| Epic Battle Simulator 1.9.40 | Android | Maintainer-reported playable, but less smooth than most games here. |
| Solar Smash 2.7.5 | Android | Maintainer-reported playable with good performance; the maintainer reports that it no longer crashes. Maximizing while pressing Play can still freeze the game, and memory use can grow as banner ads change. The maintainer puts both down to the game's ad SDK, not Bifrost. |
| Goat Simulator Free 2.21.2 | Android, Unreal Engine 4, OpenGL ES | Maintainer-confirmed play: the picture fills the window and touch works. It can't be resized, so it plays in a 2.1:1 panel in a wide window. |
| Animal Revolt Battle Simulator 4.1.9 | Android, Unity, Vulkan | Starts, but needs an APK from the official store. With any other copy, the publisher’s own check stops the game at a "not an official store package" message. |
| Uptodown | Android | Shows its home list, then asks for all-files access, which Bifrost can't grant. |
| Roblox, TrickCal | Android | Blocked: Roblox joins a game, then the server disconnects it after about 3 minutes (error 304). TrickCal 1.7.0 logged in, then closed about 10 seconds later. Other starts crash within seconds, inside a library that is probably its anti-cheat; we don't know why. On Waydroid it also crashes after login. |
| [Neverball 1.6.0](../Apps/neverball.md) | Linux, SDL2/GL | Maintainer-confirmed stable gameplay, replays, menus and fonts. |
| [Minecraft Weekend](../Apps/minecraft-weekend.md) | Linux, SDL2/GL voxel game | Maintainer-confirmed stable gameplay; chunk rendering can lag. |
| [vkQuake 1.33.1](../Apps/vkquake.md) | Linux, Vulkan | Maintainer-confirmed gameplay and menus. |
| [Doom 3 (dhewm3)](../Apps/doom3.md) | Linux, SDL2/GL | Maintainer-reported extended gameplay with sound, and mostly good performance in the demo. |
| Teeworlds | Linux, SDL2/GL | Reaches its rendering menu with sound initialized. |
| BusyBox, ToyBox | Linux CLI | Covered by the regression suite. |
| CoreMark | Linux benchmark | CRC-validated runs through `Scripts/Bench/run_benchmarks.py`. |
