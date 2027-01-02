# Install and update

Already installed? [Play an Android game](ANDROID_APK.md) · [Update](#update) · [Remove](#remove) · [Troubleshoot](#if-something-goes-wrong)

## Install

### The installer AppImage

This is the easiest way. Download the file that ends in `x86_64.AppImage` from the
[newest release](https://github.com/sloppyman2567/bifrost-emu/releases/latest). It includes Python, Qt, Java and SDL3,
and needs glibc 2.38 or newer (Ubuntu 24.04, Fedora 39, Debian 13 or later) and working OpenGL drivers.
Allow it to run as a program in your file manager and open it, or run it from its folder:

```bash
chmod +x Bifrost-Installer-*-x86_64.AppImage
./Bifrost-Installer-*-x86_64.AppImage
```

The default folder is `~/.local`. You don’t need an administrator password there.
Choose **Bifrost + Asgard** for Android games or **Bifrost** for ARM64 Linux apps only.
For Android, allow about 5 GB of free space during setup, including a download of about 350 MB.
The installer checks the install folder and the download cache separately if they’re on different drives.
Updates can reuse files and may need less space.

**Show details** opens the log. **Stop** interrupts setup. Start again to resume downloads.
After a first install, choose **Launch Asgard** to add a game. After an update, close and reopen Asgard, unless the
installer says Asgard hasn't changed.
A controller works too: the D-pad or left stick moves, A selects and B goes back. So do the arrow keys, Enter and Esc.
Choose **Uninstall** to remove Bifrost. Your Android apps and saves stay on this PC.
The terminal options are `--cli` and `--uninstall`. Linux libraries are separate.

### Build from source

For Android games, use an x86_64 Linux desktop with working graphics drivers. You need Git and Python 3.12 or newer.
Expect about 550 MB of downloads. Allow several GB of free space for setup, plus room for your games.
On Bazzite, [start in a container](#an-immutable-fedora-such-as-bazzite).

Check your CPU. This should print both `fma` and `sse4_1`:

```bash
grep -ow -E 'sse4_1|fma' /proc/cpuinfo | sort -u
```

Run these commands as yourself. If you already have the source, open its folder and skip the first line.

```bash
git clone https://github.com/sloppyman2567/bifrost-emu && cd bifrost-emu
sh install.sh
```

Choose **2** for Android games, or **1** for ARM64 Linux programs only. It installs missing packages (and asks for `sudo` if
there are any), builds Bifrost, downloads Android and installs it all under `~/.local`. If a download stops, run it again
and it carries on. At the end it prints the commands to start Bifrost and Asgard.

**Drop your game into the library**, select it and choose **Open**. Or run
`bifrost-emu "$HOME/Downloads/My Game.apk"` with your own file path.
See [APK files, updates and settings](ANDROID_APK.md). On SteamOS, Asgard can
[add itself or a game to Steam](ANDROID_APK.md#steam-shortcuts).

To run `bifrost-emu` and `asgard` by name, put `~/.local/bin` on your PATH. This works in the current terminal; add it to
your shell's startup file to keep it:

```bash
export PATH="$HOME/.local/bin:$PATH"
```

`make bootstrap` does the same as choice **2** without asking anything, except that it leaves out the Linux rootfs.
[Other install methods](#other-ways-to-install) include Debian packages and a system-wide install.

### Install a build you already have

Run `sh install.sh` and choose **3** (the same as `sh install.sh --reuse-build` or `make install-local`) to
install the existing Bifrost and Asgard files under `~/.local`. No AppImage, builds, or downloads, unless an
Android part is missing or out of date: then it lists them and asks whether to build them.
Use `sh install.sh --reuse-build --emulator` if you only want Bifrost. The installer tells you if anything is
missing. From a Git checkout it also warns if the build's recorded source files differ, or it can't verify
an older build. The warning doesn't start a build. Run `make` yourself, then repeat the install command.
Local C/C++ build files count too; unrelated files and documentation don't. The check is an advisory, not a
reproducible-build guarantee. If Make says it has nothing to do but the warning remains (for example,
after restoring old timestamps), run `make -B` to rebuild.
Without a terminal to ask on, it stops before copying anything: run `make android-provision`, then
repeat the install command.
If commands still resolve to `/usr/local`, put `~/.local/bin` first on PATH and check
with `type -a bifrost-emu asgard`.

### Only running Linux programs?

From the source folder, run `sh install.sh` and press Enter for Bifrost alone (choice **1**). The menu then offers the Linux rootfs, whether you chose **1** or **2**.
Run `bifrost-emu ./program-arm64`. Static programs need no rootfs. Dynamic Linux programs use
their own ARM64 linker and libraries: if you don't have those installed yet, run:

```sh
bifrost-emu --setup-rootfs
bifrost-emu ./program-arm64
```

The first command installs pinned guest glibc 2.44 and musl (about 4 MB, no sudo). It does not
touch Android, your host libc, or existing named profiles. Add `--glibc-2.44` if you want it in a
separate profile without replacing your default rootfs; launch with `--rootfs-profile glibc-2.44`.
An older AppImage installation may not include the setup command: run
`bash Scripts/Setup/install-rootfs.sh` from an up-to-date checkout in that case, without rebuilding.

If a program is missing a library, Bifrost tells you which one and shows a command like this, which downloads it:

```sh
bifrost-emu --setup-rootfs --for ./program-arm64
```

To start ARM64 programs without typing `bifrost-emu` each time, let Linux do it (it asks for your password once):

```sh
bifrost-emu --binfmt on
./program-arm64
```

It works in scripts too, and after a restart. `bifrost-emu --binfmt off` turns it off. If QEMU already starts ARM64 programs on your PC,
Bifrost says so and leaves it alone. It doesn't work inside containers. Android apps don't need it.

For Linux games that need
[extra libraries](../Development/ROOTFS.md#game-libraries), run `bifrost-emu --setup-rootfs --games` once,
then `bifrost-emu --rootfs-profile games ./program-arm64` to use them.

#### Give a Linux app its own desktop identity

When a Linux guest uses Bifrost’s SDL window backend on Wayland or X11, it can get a separate
desktop identity. Bifrost uses the executable's filename as the label
and keeps the window title and any icon supplied by the app. The desktop uses
its usual fallback if there's no app icon.

This makes one hidden desktop record for the executable in your user
applications directory. It doesn't add a menu shortcut, change a process name,
or move it to a separate group in System Monitor. Records contain no executable
paths or arguments. Bifrost never replaces an existing record with an automatic
one and stops adding new ones when the directory has 128 automatic records.
You can remove unwanted `org.bifrostemu.Bare.*.desktop` entries marked
`X-Bifrost-BareIdentity=1`. Set `ASGARD_DESKTOP_ENTRIES=0` to turn off automatic
registration. Programs that don't use this window backend don't write an entry.
Linux runs confined with `--rootfs` or `BIFROST_ROOT` get the same taskbar
identity when their executable is inside the selected root. The record uses
the host desktop’s data directory, not the guest root. If you override
`XDG_DATA_HOME`, the desktop must read that same directory to find the record.
This doesn't change guest file access. Android keeps Asgard's own records.

For a custom name, icon or shortcut, pick a unique ID and run:

```sh
bifrost-app run --id org.bifrostemu.Linux.MyApp -- ./program-arm64
```

For a desktop label and icon, generate a matching entry:

```sh
bifrost-app desktop --id org.bifrostemu.Linux.MyApp \
    --name 'My App' --icon applications-games -- /absolute/path/to/program-arm64
```

Save the printed text as `org.bifrostemu.Linux.MyApp.desktop` in your user applications directory
(`$XDG_DATA_HOME/applications`, normally `~/.local/share/applications`). Use `--no-display` to keep
the identity without a menu shortcut. `--icon` accepts a theme icon name or an absolute image path.
Use `--emulator` for a different Bifrost build, and `--cwd` if the app needs a specific working directory.
The command does not install an entry or replace one.
The command comes with the emulator, including emulator-only installs. From a checkout you can
use `python3 Scripts/Setup/bifrost-app.py` instead.

SDL windows can share this ID on Wayland and X11 while keeping their own window titles. Existing
SDL identity overrides take precedence; direct Wayland clients can choose their own IDs.
For a separate entry in KDE System Monitor, leave out `--no-display` and open the saved shortcut
from KDE's application menu. When KDE uses its systemd launcher, Bifrost and any processes the
guest creates share the app's own group. Look for the app name and icon in **Applications**.
Individual rows in **Processes** can still say `bifrost-emu`. Opening extra windows does not start
another emulator.

Running a command in a terminal is different. The automatic SDL taskbar identity does not move
the process tree. The explicit launcher can use the shared Asgard grouping before the guest
starts, but keeps the original group if it can't verify the local systemd user bus.

## If something goes wrong

| Problem | What to try |
|---|---|
| No Make or Python | Run `bash Scripts/Setup/install-deps.sh` in the source folder first. Check `python3 --version`: some distributions ship Python older than 3.12. |
| Download stopped | Run the same installer again in the same folder to resume. |
| A command is missing or runs an older install | Use the full commands printed by `sh install.sh`. Check `command -v bifrost-emu` and `command -v asgard` to see what your shell finds. If you chose Linux only, run `make bootstrap` to add Asgard. |
| Library won't open | It needs PyQt6 or PySide6. `make deps` installs PyQt6. The APK command works without Qt. |
| A game won't open | [Check the game's last session](ANDROID_APK.md#if-a-game-wont-start). |
| Asgard says the builds don't match | [Update both](#update) under the same prefix. Check that you're not mixing `/usr/local` and `~/.local`. |
| `sudo make install` asks for a build | Run `make` as yourself first. |

Check the [support matrix](SUPPORT.md) before [reporting an issue](https://github.com/sloppyman2567/bifrost-emu/issues).
Not every distribution has been tested, and the full bootstrap hasn't been confirmed end to end.

## Update

Open **Updates…** in Asgard (or **Check for updates…** in the gamepad menu). It checks the official GitHub
release tags, not unreleased commits. Stable installs skip previews. An AppImage preview install also sees
newer previews and stable releases.

The library also looks by itself, every two hours while it's open, and tells you when a new version is out. It only reads the list of
releases from GitHub, and it never downloads or installs anything until you choose to. To switch this off, open
**Library menu → About Bifrost…** and choose **Tell me about new versions**. The same page shows which version you have.

For an AppImage install under your home folder, choose **Download…** when a newer installer is available
for your machine. Asgard checks it against GitHub's SHA-256, then lets you open the installer at the same
prefix. Asgard waits while the installer is open, and you still choose whether to install. GitHub's checksum
verifies the download, not a publisher signature. Close games, Google windows and APK installs before updating,
and leave them closed until the installer finishes. Asgard won't replace a source or system install, change your checkout, or ask for sudo.

For a source install, check for local changes first. In your own source folder, run `git pull`, then use
the method you installed with:

- **From source:** `sh install.sh`. Choose **1** for Linux only or **2** for Android.
  Choice **3** copies the build you already have, so it won't include what you just pulled. `make bootstrap` still works too.
- **System-wide:** `make`, then `sudo make install`. If you use Asgard, run `sudo make install-asgard` too.
- **Debian packages:** rebuild and install the new packages [as below](#debian-and-ubuntu-packages), including `asgard-setup` for Android.
- **AppImage:** skip Git. Run the newer installer.

Keep Bifrost and Asgard together. An update can download the Android files again if the old ones no longer fit.
To update a game instead, [install the new file over it](ANDROID_APK.md#which-file-do-i-need).

## Remove

For the default source install, run these from the source folder. Skip any parts you didn't install.

```bash
make uninstall-asgard PREFIX="$HOME/.local"
make uninstall PREFIX="$HOME/.local"
make uninstall-rootfs PREFIX="$HOME/.local"
```

From the source folder, run `sudo make uninstall-global` to remove the source-installed emulator,
Asgard, and the default Linux rootfs from `/usr/local`. It leaves the checkout, per-user installs,
and Android apps and saves alone. To see which copies are still on your PATH, run
`type -a bifrost-emu asgard`. For distro packages, use your package manager instead.

To remove just one component, use the corresponding command above with your installation prefix.
For `/usr/local`, omit `PREFIX` and use `sudo`.
The [games profile](../Development/ROOTFS.md#installing-one) has its own removal command.
Removing Asgard leaves your Android apps and data in place, normally in `~/.local/share/bifrost/android`.

## Other ways to install

### Debian and Ubuntu packages

Build both packages from the source folder. For Android windows you'll need SDL3 3.2 or newer
(`libsdl3-dev` and `libsdl3-0`). If it's missing from your distribution, use [the default install](#install) instead.

```bash
sudo apt install build-essential debhelper pkg-config libavcodec-dev libavutil-dev libswscale-dev \
     libegl-dev libffi-dev libgl-dev libsdl3-dev libsdl2-dev libwayland-dev libx11-dev
make deb
sudo apt install ../bifrost-emu_*.deb
```

For Android, also run:

```bash
sudo apt install ../bifrost-emu-asgard_*.deb
asgard-setup
export PATH="$HOME/.local/bin:$PATH"
asgard launcher
```

If the parent folder has several versions, use the exact new filenames instead of the wildcards.

### For all users, under /usr/local

Run these in your source folder. Build as yourself and use `sudo` only for the install steps.

```bash
make deps
make -j"$(nproc)"
sudo make install
sudo make install-asgard
```

Skip the last line for Linux only. To add a system-wide Linux rootfs, first run
`Scripts/Setup/install-rootfs.sh` as yourself to fetch the toolchains. Then run `sudo make install-rootfs`.

### Only the emulator, without Android

[Use the interactive installer](#only-running-linux-programs) or build without installing:

```bash
make deps
make -j"$(nproc)"
./bifrost-emu ./program-arm64
```

Replace `./program-arm64` with a static ARM64 binary. Add `-v` before its path for execution stats.

### An immutable Fedora such as Bazzite

Build and run in the same [Distrobox](https://distrobox.it) container:

```bash
distrobox create --name bifrost --image registry.fedoraproject.org/fedora-toolbox:44
distrobox enter bifrost
```

Inside it, open your source folder, run `sh install.sh` and choose **2** for Android or **1** for Linux only.
Use the PATH line from [Install](#install). The Fedora check didn't cover Distrobox or graphics;
see [what was tested](SUPPORT.md).

## Good to know

- If your CPU lacks SSE4.1 or FMA3, the JIT won't start. The slower `--no-jit` interpreter is available on x86_64.
- `sh install.sh --help` explains `--prefix`, `--skip-deps` and `--dry-run`. The installer and bootstrap build
  SDL3 from source if needed. Check [tool discovery](../Development/Android/ANDROID_APK_REFERENCE.md#setup-and-use) for tools outside PATH.
- If the managed launcher doesn't match its sources, update the installed copy. For a run from the source folder, use `make android-provision`.
