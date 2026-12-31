<div align="center">

<img src="Assets/Branding/bifrost-emu-icon.svg" alt="bifrost-emu icon" width="96" height="96">

# bifrost-emu

Play Android games, use Android apps and run ARM64 Linux programs on an ordinary x86_64 Linux PC.

[Website](https://sloppyman2567.github.io/bifrost-emu/) · [Install](Docs/Players/INSTALL.md) · [Play an APK](Docs/Players/ANDROID_APK.md) · [What has been run](Docs/Players/COMPATIBILITY.md) · [Screenshots](Docs/Players/SCREENSHOTS.md) · [Changelog](Docs/Project/CHANGELOG.md)

[![CI](https://github.com/sloppyman2567/bifrost-emu/actions/workflows/ci.yml/badge.svg)](https://github.com/sloppyman2567/bifrost-emu/actions/workflows/ci.yml)
[![Source version: 2.7.0](https://img.shields.io/badge/version-2.7.0-green.svg)](Docs/Project/CHANGELOG.md)
[![Android games: 26 of 31 playable](https://img.shields.io/badge/Android%20games-26%20of%2031%20playable-brightgreen.svg)](Docs/Players/COMPATIBILITY.md)
[![License: 0BSD](https://img.shields.io/badge/license-0BSD-blue.svg)](LICENSE)

<img src="Docs/Images/SubwaySurfers-2026-12-29/gameplay-tv.webp" alt="Subway Surfers at about 165 FPS on a desktop PC (Android)" width="800">
<br>
<img src="Docs/Images/AzurLane-2026-11-01/home.png" alt="Azur Lane home screen (Android)" width="32%">
<img src="Docs/Images/Neverball-2026-10-04/gameplay.png" alt="Neverball gameplay (Linux)" width="32%">
<img src="Docs/Images/MinecraftWeekend-2026-10-04/daytime.png" alt="Minecraft Weekend (Linux)" width="32%">

</div>

## What it is

Bifrost translates ARM64 code as it runs. You don't need a phone or a virtual machine.
For Android games, **Asgard** handles installation, settings and the game library.
For ARM64 Linux programs, use **bifrost-emu** directly.

## Quick start

Already installed? [Open a game in Asgard](Docs/Players/ANDROID_APK.md).

Download the installer (the file that ends in `x86_64.AppImage`) from the
[newest release](https://github.com/sloppyman2567/bifrost-emu/releases/latest), allow it to run as a program and open it.
You'll need x86_64 Linux with glibc 2.38 or newer, a CPU with SSE4.1 and FMA3, and about 5 GB of free space for Android.
[Check requirements or choose another install method](Docs/Players/INSTALL.md).

Drop an APK, APKM, APKS or XAPK into the library, select the game and choose **Open**.
To install and start it from a terminal, run `bifrost-emu "$HOME/Downloads/My Game.apk"` with your own file path.

### Build from source

```bash
git clone https://github.com/sloppyman2567/bifrost-emu && cd bifrost-emu
sh install.sh
```

The menu asks what you want:

- **1** installs Bifrost alone, for ARM64 Linux programs.
- **2** adds Asgard, for Android games.
- **3** installs what you've already built, without building it again.

It installs missing packages, builds everything under `~/.local` and prints the commands to start it.
For Linux programs, say yes when it offers the Linux rootfs (about 4 MB), then run `bifrost-emu ./program-arm64`.

## Does my game run?

**26 of 31 Android games** and **4 of 5 Linux games** we've tried are playable. Roblox and TrickCal are blocked. The Japanese
version of Umamusume is playable for now: an update to the game could block it again.
[Check the tested versions and known issues](Docs/Players/COMPATIBILITY.md) before downloading a game.

**Found a game or app that works?** Tell us in [the pinned issue on GitHub](https://github.com/sloppyman2567/bifrost-emu/issues/9) with a short description of how it
runs, and a picture or a video if you can.

## Good to know

| | |
|---|---|
| Some phone features are missing | Sound and video work, but there's no camera, GPS or motion sensor, so you can't steer a game by tilting. |
| Google sign-in | It works in several games, such as Zenless Zone Zero and Arknights, but can fail in others. |
| ARM64 only | An app that ships only 32-bit ARM or x86 code cannot start. |
| Linux distributions | Most newer ones should work. Our automatic tests run on Ubuntu 24.04; see the [support page](Docs/Players/SUPPORT.md). |

> [!WARNING]
> Read the [security model](Docs/Project/SECURITY.md) before running a program you do not trust.

## Learn more

[All guides](Docs/README.md) · [Controls and display](Docs/Players/Controls.md) · [Saves and updates](Docs/Players/Saves.md)

- [Install, update or remove Bifrost](Docs/Players/INSTALL.md)
- [Install a game, change settings or troubleshoot Asgard](Docs/Players/ANDROID_APK.md)
- [Set up libraries for Linux programs](Docs/Development/ROOTFS.md#installing-one)
- [Roadmap](Docs/Project/roadmap.md) and [changelog](Docs/Project/CHANGELOG.md)

### For developers

[Build and contribute](Docs/Development/BUILDING.md) · [Architecture](Docs/Development/ARCHITECTURE.md) · [Developer guides and references](Docs/Development/README.md)

## License

The original code is under the [0BSD license](LICENSE): use it for anything, no credit needed. Reused Android material keeps its own license, and so do third-party
fixtures and game assets: see [LICENSES/](LICENSES/README.md) and the [third-party notes](Docs/Project/THIRD_PARTY.md).
