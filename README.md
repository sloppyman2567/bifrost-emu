<div align="center">

<img src="Assets/Branding/bifrost-emu-icon.svg" alt="bifrost-emu icon" width="96" height="96">

# bifrost-emu

Play Android games and run ARM64 Linux programs on an ordinary x86_64 Linux PC.

[Website](https://sloppyman2567.github.io/bifrost-emu/) · [Install](Docs/Players/INSTALL.md) · [Play an APK](Docs/Players/ANDROID_APK.md) · [What has been run](Docs/Players/COMPATIBILITY.md) · [Screenshots](Docs/Players/SCREENSHOTS.md) · [Changelog](Docs/Project/CHANGELOG.md)

[![CI](https://github.com/sloppyman2567/bifrost-emu/actions/workflows/ci.yml/badge.svg)](https://github.com/sloppyman2567/bifrost-emu/actions/workflows/ci.yml)
[![Source version: 2.2.0](https://img.shields.io/badge/version-2.2.0-green.svg)](Docs/Project/CHANGELOG.md)
[![Android games: 16 of 19 playable](https://img.shields.io/badge/Android%20games-16%20of%2019%20playable-brightgreen.svg)](Docs/Players/COMPATIBILITY.md)
[![License: Unlicense](https://img.shields.io/badge/license-Unlicense-blue.svg)](http://unlicense.org/)

<img src="Docs/Images/SpongeBob-2026-11-29/gameplay-loop.webp" alt="SpongeBob: Krusty Cook-Off played on an ultrawide monitor at 60 FPS (Android)" width="100%">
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
You'll need x86_64 Linux with glibc 2.38 or newer, a CPU with SSE4.1 and FMA3, and about 7 GB of free space for Android.
[Check requirements or choose another install method](Docs/Players/INSTALL.md).

Drop an APK, APKM, APKS or XAPK into the library, select the game and choose **Play**.
To install and play directly, run `bifrost-emu "$HOME/Downloads/My Game.apk"` with your own file path.

### Build from source

You'll also need Git, Make and Python 3.12+.

```bash
git clone https://github.com/sloppyman2567/bifrost-emu && cd bifrost-emu
make bootstrap
export PATH="$HOME/.local/bin:$PATH"
asgard launcher
```

Already built and provisioned the checkout? Run `make install-local` (option **3** in `sh install.sh`) to copy it to `~/.local` without an AppImage, a rebuild, or a download.

**Only running ARM64 Linux programs?** Use `sh install.sh` instead of `make bootstrap` and choose **1**.
Use the same PATH line. For a static binary, run `bifrost-emu ./program-arm64`. For a dynamically linked
program, use `bifrost-emu --setup-rootfs` (about 4 MB) if you need the Linux libraries, then run `bifrost-emu ./program-arm64`.

## Does my game run?

Players report **16 of 19 Android games** and **4 of 5 Linux games** playable.
Solar Smash can still freeze if you maximize the window while pressing Play.
Zenless Zone Zero can crash at login. Roblox and TrickCal are blocked.
[Check the tested versions and known issues](Docs/Players/COMPATIBILITY.md) before downloading a game.

## Good to know

| | |
|---|---|
| Android is experimental | Google Play services come from microG. Google sign-in works in Zenless Zone Zero, Arknights and Azur Lane (maintainer-reported), and Hungry Shark World connects through Play Games; other games' Play Games sign-in may still fail. Media decoding and many system services are partial or missing. |
| ARM64 only | An app that ships only 32-bit ARM or x86 code cannot start. |
| x86_64 Linux only | Other distributions should work, but only Ubuntu 24.04 is tested in CI; see the [support matrix](Docs/Players/SUPPORT.md). |

> [!WARNING]
> Read the [security model](Docs/Project/SECURITY.md) before running a program you do not trust.

## Learn more

[All guides](Docs/README.md) · [Controls and display](Docs/Players/Controls.md) · [Saves and updates](Docs/Players/Saves.md)

- [Install, update or remove Bifrost](Docs/Players/INSTALL.md)
- [Install a game, change settings or troubleshoot Asgard](Docs/Players/ANDROID_APK.md)
- [Set up libraries for Linux programs](Docs/Development/ROOTFS.md#installing-one)
- [Roadmap](Docs/Project/roadmap.md) and [changelog](Docs/Project/CHANGELOG.md)

### For developers

[Build and contribute](Docs/Development/BUILDING.md) · [Source layout](Docs/Development/ARCHITECTURE.md) · [Developer guides and references](Docs/Development/README.md)

## License

The original code is under the [Unlicense](LICENSE). Reused Android material keeps its own licence, and so do third-party
fixtures and game assets: see [LICENSES/](LICENSES/README.md) and the [third-party notes](Docs/Project/THIRD_PARTY.md).
