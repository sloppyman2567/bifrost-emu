<div align="center">

<img src="Assets/Branding/bifrost-emu-icon.svg" alt="bifrost-emu icon" width="96" height="96">

# bifrost-emu

Play Android games and run ARM64 Linux programs on an ordinary x86_64 Linux PC.

[Website](https://sloppyman2567.github.io/bifrost-emu/) · [Install](Docs/INSTALL.md) · [What has been run](Docs/COMPATIBILITY.md) · [Screenshots](Docs/SCREENSHOTS.md) · [Changelog](Docs/CHANGELOG.md)

[![CI](https://github.com/sloppyman2567/bifrost-emu/actions/workflows/ci.yml/badge.svg)](https://github.com/sloppyman2567/bifrost-emu/actions/workflows/ci.yml)
[![Version: 2.0.0](https://img.shields.io/badge/version-2.0.0-green.svg)](Docs/CHANGELOG.md)
[![Android games: 15 of 19 playable](https://img.shields.io/badge/Android%20games-15%20of%2019%20playable-brightgreen.svg)](Docs/COMPATIBILITY.md)
[![License: Unlicense](https://img.shields.io/badge/license-Unlicense-blue.svg)](http://unlicense.org/)

<img src="Docs/Images/SpongeBob-2026-11-29/gameplay-loop.webp" alt="SpongeBob: Krusty Cook-Off played on an ultrawide monitor at 60 FPS (Android)" width="100%">
<br>
<img src="Docs/Images/AzurLane-2026-11-01/home.png" alt="Azur Lane home screen (Android)" width="32%">
<img src="Docs/Images/Neverball-2026-10-04/gameplay.png" alt="Neverball gameplay (Linux)" width="32%">
<img src="Docs/Images/MinecraftWeekend-2026-10-04/daytime.png" alt="Minecraft Weekend (Linux)" width="32%">

</div>

## What it is

Give bifrost-emu an `.apk` or an ARM64 program and it runs it on your PC, using your own graphics card, sound and controller.
There is no phone, no emulated device and no virtual machine to set up. It translates the program while it runs.

| | |
|---|---|
| Bifrost | Runs ARM64 Linux programs: command-line tools, SDL and OpenGL games, Vulkan games. |
| Asgard | Its Android layer. `bifrost-emu game.apk` installs a game and starts it, and `asgard launcher` opens a library of what you installed. |

> [!NOTE]
> Most games tried so far play well, but it isn't production grade yet, so expect some rough edges, especially with
> Android apps.
> [What has been run](Docs/COMPATIBILITY.md) says which.

## Quick start

You need an x86_64 Linux PC with SSE4.1 and FMA3, about 1.3 GB to download and about 1.3 GB of disk for the Android part.

```bash
git clone https://github.com/sloppyman2567/bifrost-emu && cd bifrost-emu
make bootstrap       # installs what it needs, builds, downloads the Android runtime; under ~/.local
```

`sh install.sh` asks instead: the emulator alone (then whether to add a Linux rootfs) or the emulator with Asgard.

Already built and provisioned the checkout? Run `sh install.sh --reuse-build` (or choose **3** in the installer) to copy it to `~/.local` without an AppImage, a rebuild, or a download.

Add `~/.local/bin` to your `PATH`. If a download stops, run the command again: it resumes. Then:

```bash
bifrost-emu game.apk              # installs and runs an Android app (.apk, .apkm, .apks, .xapk)
asgard launcher                   # a library of the apps you installed
bifrost-emu ./program-arm64       # runs an ARM64 Linux program
bifrost-emu --setup-rootfs        # once, if a Linux program needs shared libraries
```

Updating, removing, Debian packages and immutable systems such as Bazzite are in [Install and update](Docs/INSTALL.md).

## Does my game run?

15 of the 19 Android games tried so far are playable on bifrost-emu, according to the people who played them: SpongeBob Krusty
Cook-Off, Azur Lane, Arknights, Umamusume (Global), Subway Surfers, Goat Simulator and more. Zenless Zone Zero and Solar Smash run but can
crash, and Roblox and TrickCal don't work yet. On the Linux side, 4 of 5 games are playable, including Neverball and Doom 3. The full list,
with versions, frame rates and known problems, is [What has been run](Docs/COMPATIBILITY.md).

## Good to know

| | |
|---|---|
| Android is experimental | Google Play services come from microG. Google sign-in works in Zenless Zone Zero, Arknights and Azur Lane (maintainer-reported), and Hungry Shark World connects through Play Games; other games' Play Games sign-in may still fail. Media decoding and many system services are partial or missing. |
| ARM64 only | An app that ships only 32-bit ARM or x86 code cannot start. |
| x86_64 Linux only | Other distributions should work, but only Ubuntu 24.04 is tested in CI; see the [support matrix](Docs/SUPPORT.md). |

> [!WARNING]
> Read the [security model](Docs/SECURITY.md) before running a program you do not trust.

## Learn more

| I want to | Read |
|---|---|
| Install, update or remove | [Install and update](Docs/INSTALL.md) |
| Manage Android apps, settings and saves | [APK guide](Docs/Android/ANDROID_APK.md) |
| Run Linux programs that need libraries | [Rootfs guide](Docs/ROOTFS.md) |
| See what is planned | [Roadmap](Docs/roadmap.md) and [changelog](Docs/CHANGELOG.md) |
| Build it, change settings, report a bug or contribute | [Build, configure and contribute](Docs/BUILDING.md) |
| Understand how it works | [Source layout](Docs/ARCHITECTURE.md), [JIT guide](Docs/JIT.md), [profiling](Docs/PROFILING.md), [speed](Docs/PERFORMANCE.md) |
| Use it from my own program | [Embedding](Docs/EMBEDDING.md) |
| Run the tests | [Test guide](Docs/TESTS.md) |

## License

The original code is under the [Unlicense](LICENSE). Reused Android material keeps its own licence, and so do third-party
fixtures and game assets: see [LICENSES/](LICENSES/README.md) and the [third-party notes](Docs/THIRD_PARTY.md).
