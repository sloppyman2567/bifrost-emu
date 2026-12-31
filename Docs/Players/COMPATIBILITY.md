# What has been run

**31 Android games recorded (2026-12-31): 25 playable** on bifrost-emu. Animal Revolt Battle Simulator,
Coin Master and Earn to Die Lite **start**, and **3 are blocked** (Roblox, TrickCal and the Japanese Umamusume).
Of the Linux games, **4 of 5 are playable**; Teeworlds only reaches its menu. Umamusume counts twice, as its Global and
JP versions. JP was playable on December 29 and 30, 2026, until the game brought its device check back.
Apps such as YouTube and Firefox are not counted.

The app library and `asgard compat` read the Android statuses from
[`Scripts/Android/compatibility.json`](../../Scripts/Android/compatibility.json), and [`Apps/`](../Apps/) has longer pages for some games.

"Playable" means we played it ourselves. How well a game runs depends on your PC: "good performance" is what we saw on our own.

**Found a game or app that works?** Comment on [the pinned issue on GitHub](https://github.com/sloppyman2567/bifrost-emu/issues/9) with a short description of how it runs,
and a picture or a video if you can. Its version and your graphics card help too. Hide your name, player ID and email address before you post.

| Program | Kind | Status |
|---|---|---|
| [SpongeBob – Krusty Cook-Off 5.12.0](../Apps/spongebob.md) | Android, Unity/IL2CPP | Playable, tried up to level 16, with good performance; both age choices reach the lobby. |
| [Azur Lane 9.3.7](../Apps/azur-lane.md) | Android, Unity/IL2CPP | Playable online through a finished battle with good performance, sound and Google sign-in. On the LineageOS image its first launch after install crashed once before 2.0.0; the likely cause is fixed and it hasn't happened again. |
| [Arknights 37.7.41](../Apps/arknights.md) | Android, Unity/IL2CPP | Playable: a battle with good performance, and Google sign-in works. |
| The Battle Cats 15.7.0 | Android | Playable and stable, with good performance. The game limits itself to 30 FPS. |
| [Umamusume: Pretty Derby](../Apps/umamusume.md) | Android, Unity | Global 1.36.0: playable with good performance; the game limits itself to 30 FPS. Set Android emulator flag to Off (with it on, the game closes at start). JP 2.34.0: blocked since December 31, 2026. It asks Google Play to vouch for the device, then says that playing on this device isn't allowed. The same version was playable on the two days before, when it didn't ask. Bifrost doesn't bypass or fake that check. |
| Subway Surfers 3.72.10 | Android, Unity/IL2CPP | Playable and stable, with very good performance; ads work. On a Steam Deck in Desktop mode it runs well too, in landscape across the 16:10 screen with no black bars, a little stretched at that shape. It works in Game Mode as well. The JIT disk cache is on for this game unless you turn it off; it can take up to 1 GB. |
| World of Tanks Blitz 11.22.0.925 | Android, OpenGL ES | Playable and stable: connected to a server and won a battle, with no graphical errors. It needs 2.2.2 or newer; older versions close at the opening screen. |
| Geometry Dash Lite 2.2.148 | Android, Cocos2d-x | Playable and stable, with very good performance. It keeps the shape it opened at, because a later resize keeps the old layout until the next scene. |
| Hill Climb Racing 1.66.2 | Android, Cocos2d-x, OpenGL ES | Playable, tried for a run on the first stage, with sound and very good performance; ads work. A very wide window has black bars at the sides. |
| Bloons Monkey City 1.13 | Android, OpenGL ES | Playable, tried for a few minutes, with sound and very good performance. |
| Chess (AI Factory) 4.24 | Android | Playable against the computer, with sound and very good performance. |
| Smash Hit 1.5.15 | Android, OpenGL ES | Playable up to a checkpoint so far, with very good performance. It keeps the shape it opened at, because the game closes itself when its window changes size. |
| Melon Sandbox 38.666.2 | Android, Unity/IL2CPP | Playable and stable, with good performance. Startup can be slow. In offline tests, the first frame took about 17 seconds with an empty JIT disk cache and 13 seconds with a populated one. |
| Zenless Zone Zero 3.4.0 | Android, Unity/IL2CPP, Vulkan | Playable and stable: the city, puzzles and battles work. Performance can be good, but it depends on your PC, and we've only run it on an AMD card. Use 2.4.0 or newer and turn on the JIT disk cache for fewer hitches. Don't set **Graphics** to OpenGL only. If the picture is blurry, it's sharper with [**Graphics card name**](ANDROID_APK.md#per-app-settings) set to `Adreno (TM) 750`. |
| Honkai: Star Rail 4.8.0 | Android, Unity/IL2CPP, OpenGL ES | Playable: battles work, with good performance. That depends on your PC, and we've only run it on an AMD card. Tested with 2.3.0. |
| Fate/Grand Order (English) 2.96.1 | Android, Unity, OpenGL ES | Playable: the game data downloads, and a battle with a training golem works. Tested with 2.4.0. |
| Plants vs. Zombies FREE 3.19.0 | Android, Cocos2d-x, OpenGL ES | Playable. Use 2.4.1 or newer: older versions ignore clicks and touches in this game. |
| Doki Doki Literature Club 1.3.11.1 | Android, Ren'Py (SDL2, GLES) | Playable, tried into the story, with clean sound. It keeps the shape it opened at, because resizing turns images black (the game's own resize code). |
| Hungry Shark Evolution 14.5.0, Hungry Shark World 8.2.6 | Android | Both are playable and stable. Hungry Shark World has good performance, signs in to Google Play Games, keeps its progress and mostly gets through ads without trouble. |
| Firefox 159.0 | Android | Works. Web pages open and scroll in short sessions. Downloads, picking a picture to upload, and copying and pasting pictures work. Videos play, and signing in to a Google account works. So do notifications, such as the pause button of a video. |
| YouTube 21.42.247 | Android | Shows the home screen, searches and plays video; not confirmed as fully working. |
| [Oddmar](../Apps/oddmar.md) | Android, Unity/IL2CPP | Playable and very stable, with very good performance. |
| Family Island 2026440.1.95596 | Android, Defold | Playable: stable and smooth. Performance depends on your PC. It keeps the shape it opened at, because a later resize keeps the old layout until the next scene. |
| Epic Battle Simulator 1.9.40 | Android | Playable, but less smooth than most games here. |
| Solar Smash 2.7.5 | Android | Playable with good performance, and it no longer crashes. Maximizing while pressing Play can still freeze the game, and memory use can grow as banner ads change. Both seem to come from the game's ads, not Bifrost. |
| Goat Simulator Free 2.21.2 | Android, Unreal Engine 4, OpenGL ES | Playable: the picture fills the window and touch works. It can't be resized, so it plays in a 2.1:1 panel in a wide window. |
| Animal Revolt Battle Simulator 4.1.9 | Android, Unity, Vulkan | Starts, but needs an APK from the official store. With any other copy, the publisher’s own check stops the game at a "not an official store package" message. |
| Earn to Die Lite 1.0.40 | Android, Cocos2d-x, OpenGL ES | Starts, says “Not installed from Google Play”, then stays on a white screen. Our copy wasn't from the Play Store, and Bifrost doesn't bypass store checks. It also crashed once, right after its window was resized. |
| Coin Master 3.5.2270 | Android, Unity/IL2CPP | Starts, then stops at 99% on the loading screen, where it keeps asking for a Play Integrity token. We tried it signed out, with attestation off in microG. Bifrost doesn't bypass or fake that check. |
| Uptodown | Android | Shows its home list, then asks for all-files access, which Bifrost can't grant. |
| Roblox, TrickCal | Android | Blocked: Roblox 2.750.2046 doesn't allow emulators. It joins a game, then the server disconnects it after about a minute: “Roblox cannot be used in an emulated environment.” TrickCal 1.7.0 checks for root. It logs in, then says the device is rooted or closes itself on purpose. Bifrost isn't rooted; the game probably reacts to the test keys LineageOS is signed with. On Waydroid it also crashes after login. |
| [Neverball 1.6.0](../Apps/neverball.md) | Linux, SDL2/GL | Playable and stable, with replays, menus and fonts. |
| [Minecraft Weekend](../Apps/minecraft-weekend.md) | Linux, SDL2/GL voxel game | Playable and stable; chunk rendering can lag. |
| [vkQuake 1.33.1](../Apps/vkquake.md) | Linux, Vulkan | Playable, menus too. |
| [Doom 3 (dhewm3)](../Apps/doom3.md) | Linux, SDL2/GL | Playable with sound, and mostly good performance in the demo. |
| Teeworlds | Linux, SDL2/GL | Reaches its rendering menu with sound initialized. |
| BusyBox, ToyBox | Linux CLI | Covered by the regression suite. |
| CoreMark | Linux benchmark | CRC-validated runs through `Scripts/Bench/run_benchmarks.py`. |
