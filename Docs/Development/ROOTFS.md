# Guest rootfs

A guest rootfs holds the AArch64 libraries (glibc and musl) that dynamically
linked programs load. bifrost-emu finds one without flags, like
`qemu-aarch64 -L`. It contains no `/proc` or `/dev` content; those are
synthesized at run time.

## Where bifrost-emu looks

1. `--rootfs PATH`, `BIFROST_ROOT` or `[paths] rootfs`: PATH is the library root
   **and** the guest's `/`. Absolute guest paths resolve inside it and escape
   attempts are blocked (see [filesystem boundaries](../Project/SECURITY.md)). It wins over everything below.
2. Otherwise the first of these that contains `lib/ld-linux-aarch64.so.1`,
   `lib64/ld-linux-aarch64.so.1` or `lib/ld-musl-aarch64.so.1`:
   `<executable dir>/rootfs`, `<executable dir>/../share/bifrost/rootfs`,
   `$XDG_DATA_HOME/bifrost/rootfs` (default `~/.local/share/bifrost/rootfs`),
   `/usr/local/share/bifrost/rootfs`, `/usr/share/bifrost/rootfs`.
   With a profile selected (below), the same five places are searched for its
   `rootfs.d/NAME` instead.
   This one supplies libraries only; the guest still sees host paths, except
   that its library directories resolve in the rootfs (library overlay, below).

`<prefix>/bin/bifrost-emu` therefore finds `<prefix>/share/bifrost/rootfs`
whatever the prefix. With none found, a program whose libc is missing stops with
a message listing these places.

### Profiles

A named rootfs is installed beside the default one, in `rootfs.d/NAME` under the same data directories
(`<data>/bifrost/rootfs.d/NAME`, `<executable dir>/rootfs.d/NAME`). Select it with `--rootfs-profile NAME`,
`BIFROST_ROOTFS_PROFILE=NAME` or `[paths] profile = "NAME"`; `bifrost-emu --rootfs-list` shows the installed ones
(`*` marks the one in use). `bifrost-emu --rootfs-default NAME` saves one in your config so you need no flag (`default` goes back),
changing only that line and warning if another config file or the environment overrides it. A profile supplies libraries only and does not confine guest paths, like the default
rootfs; `--rootfs` / `BIFROST_ROOT` still sets the sandboxed root and wins over a profile. A profile that is not
installed is an error naming the places searched, not a fall back to another rootfs. Names are letters, digits,
`.`, `_` and `-`, up to 64, not starting with `.`.

### Library overlay

With a discovered rootfs or profile (no `--rootfs`), a read-only access by
the guest to an absolute path under `/lib`, `/lib64`, `/usr/lib`, `/usr/lib64` or
`/etc/ld.so.cache` (open, stat, access, readlink) is answered by the rootfs and by
nothing else: a missing file is `ENOENT`, never the host's x86-64 file at that path.
Resolution is confined inside the rootfs, so its absolute symlinks stay in it. This is
what lets a guest `ld.so` (`--guest-ld`) find its libraries. Every other path, and every
write, goes to the host as before; with `--rootfs` the whole sandbox applies instead.

### Host-backed libraries

Under the built-in linker, a rootfs may hold real AArch64 Mesa (`libEGL.so.1`, `libGL`, `libGLESv2`,
`libwayland-*`, `libgbm`, `libvulkan`), but those sonames still bind to the host GL/display thunks, so graphical
programs behave the same with or without a rootfs that has them. A copy the program brings itself (its
RUNPATH/RPATH, `LD_LIBRARY_PATH`) is loaded as guest code, and so is `libX11` (the X11 wire-protocol test needs the
real one). Audio libraries load their real copy when the rootfs has one. Under `--guest-ld` a real rootfs file is
always used, as with the native linker. A rootfs without the real library falls back to the thunk; the thunk's OpenAL
is a small stub, which is why Linux games need the `games` profile below.

## Installing one

```sh
./bifrost-emu --setup-rootfs                 # same as install-rootfs.sh below, with its options
./bifrost-emu --setup-rootfs --glibc-2.44     # pinned runtime only; profile glibc-2.44
./Scripts/Setup/install-rootfs.sh            # for your user (~/.local/share/bifrost/rootfs)
./Scripts/Setup/install-rootfs.sh --full     # also the real-world and curl libraries
./Scripts/Setup/install-rootfs.sh --profile NAME   # a named rootfs: <data>/rootfs.d/NAME
./Scripts/Setup/install-rootfs.sh --games    # profile "games": plus OpenAL, SDL2_ttf/image/mixer, Vorbis, libsndfile, libpng, libjpeg, libcurl, ...
./Scripts/Setup/install-rootfs.sh --games --rebuild   # rebuild the profile from scratch instead of updating it
make && sudo make install install-rootfs    # system-wide, in $(PREFIX)/share/bifrost/rootfs (build as yourself first)
./Scripts/Setup/install-rootfs.sh --uninstall                # remove your user's rootfs
./Scripts/Setup/install-rootfs.sh --uninstall --profile games   # a profile is removed on its own
sudo make uninstall-rootfs                                   # the system-wide one in /usr/local (PREFIX=DIR for another)
```

`bifrost-emu --setup-rootfs [OPTIONS]` runs `Scripts/Setup/install-rootfs.sh` with the same options and exits with
its status. It finds the script beside the executable (a checkout or `build/<config>/`) or under the prefix installed by `make install` or the Debian package, in
`<prefix>/share/bifrost/setup`, which it first copies to `$XDG_CACHE_HOME/bifrost/setup` (default `~/.cache/bifrost/setup`)
because the scripts download and build next to themselves; downloaded toolchains stay there between runs. An executable
with neither exits 127 and says so. The installer AppImage does not bundle the Linux setup scripts.
If you installed only through that AppImage, run `bash Scripts/Setup/install-rootfs.sh --glibc-2.44` from an
up-to-date source checkout instead. Then use your installed emulator to launch the program. You do not need
to build another emulator.

For a small glibc 2.44 setup, run `bifrost-emu --setup-rootfs --glibc-2.44`. Then use
`bifrost-emu --guest-ld --rootfs-profile glibc-2.44 ./program-arm64`. The profile downloads about 4 MB of
AArch64 glibc, GCC runtime libraries, and musl from an official Debian snapshot. It checks every package
against its pinned SHA-256 before copying any libraries; it does not run the packages' install scripts.
Use `--no-fetch` to rebuild from that checked cache without downloading the runtimes.

The new profile needs no sudo by default and does not replace your default rootfs, host libc or Asgard data.
Add `--games` for the extra game libraries in a separate `games-glibc-2.44` profile (a larger download).
Use `--profile NAME` to select another destination; if you reuse a profile name, the installer replaces
that profile. Run `bifrost-emu --setup-rootfs --glibc-2.44 --uninstall` to remove just the base 2.44 profile.

Without `--glibc-2.44`, `install-rootfs.sh` downloads the glibc and musl toolchains into `Tools/` (about
235 MB) when they are missing, builds the rootfs with `setup-rootfs.sh` in a
staging directory beside the destination and checks both loaders and glibc before
replacing an existing rootfs. It won't replace a nonempty directory without an
AArch64 loader. If the rootfs is a symlink to a valid installation, a reinstall
or game library update replaces the link with a directory and leaves its target
alone. If the final rename fails, the installer tries to restore the old tree
or link. If that also fails, it prints the backup path so you can recover it.
`make uninstall` removes the setup tools, not the rootfs or cached toolchains.
The `make install-rootfs` target never downloads: run the
script once as your user before `sudo make install-rootfs`. `DESTDIR` and
`PREFIX` work as for `make install`. The installed base rootfs is about 70 MB.

The libraries `--full` adds are optional: if the Debian mirror fails, the script shows curl's error and a warning and still
installs the rootfs without them. Run `--full` again later to add them. Package versions come from the Debian index.

### Game libraries

The rootfs and its profiles are for Linux programs; Android apps use neither, because Asgard brings its own.
`--games` (profile `games` unless `--profile` says otherwise) runs `Scripts/Setup/fetch-game-libs.py`, which downloads
pinned Debian `trixie` arm64 packages for the libraries Linux games link against and their dependencies (about 70 packages: OpenAL,
SDL2_ttf/image/mixer, Vorbis/Opus/FLAC/mpg123/libsndfile, libpng/jpeg/tiff/webp, FreeType, libcurl with its TLS stack, SQLite, libxml2),
unpacks only their shared libraries into `usr/lib`, rebuilds `ld.so.cache` and records the packages in
`etc/bifrost-game-libs.txt`. Checked: Packages.xz against the `Release` file's SHA-256 and every `.deb` against the index
(SHA-256 and size), all over HTTPS; the `Release` signature is not verified. Never installed: the C runtime and the
libraries bifrost-emu serves from the host (ALSA, PulseAudio, PipeWire, SDL2, Mesa/GL, X11, Wayland, ...), because a real copy
would shadow the host-backed one. The install fails when a package needs a newer glibc than the rootfs has. No game data
is fetched. When the destination already is a rootfs, `--games` first runs `fetch-game-libs.py --check`, which compares
`etc/bifrost-game-libs.txt` with the suite's current index: if nothing is new or changed it stops, otherwise it copies the
installed rootfs to a staging directory, downloads only the new or changed packages, rebuilds `ld.so.cache` and renames it
into place (no toolchains needed; packages dropped from the list leave their old files behind until `--rebuild`).
If `libcurl.so.4` is missing, check that the games profile is installed and selected:

```sh
bifrost-emu --setup-rootfs --games
bifrost-emu --guest-ld --rootfs-profile games ./game
```

### Choose the Linux dynamic linker

The built-in Linux linker is deprecated, but stays the default for now so existing commands keep working. Use
`bifrost-emu --guest-ld ./program` for new launches. It runs dynamic programs under the rootfs's own `ld.so`, as the
kernel would. Static Linux programs and Android are unchanged.

The guest linker uses the `ld.so.cache` written by rootfs setup. It works with an automatically found rootfs or
an explicit `--rootfs`. If the guest library is absent, Bifrost can provide an in-memory stub for a
[host-backed library](#host-backed-libraries).

With the games profile, dhewm3 ran for two minutes under each linker without input. Neverball ran in an earlier test,
but the later `--rootfs-profile games` run lacked `libudev.so.1` for `libopenhmd`. vkQuake crashed at
startup under `--guest-ld` before its worker-stack fix; that run wasn't repeated afterward. See
[remaining linker work](../Project/roadmap.md#linux-games-linker-rootfs-and-performance).

## Contents

`lib/` and `lib64/` (glibc and musl loaders, libc, libm, libgcc_s, NSS modules),
`usr/lib/` (libstdc++, gconv), `etc/` (passwd, group, hosts, nsswitch,
`ld.so.cache` for `--guest-ld`, the installer's timezone), `bin/sh` when
`Tests/Apps/toybox` exists, empty `tmp`/`proc`/`dev`/`sys` mountpoints, and
Android-style `/system`, `/vendor`, `/data`, `/sdcard` scaffolding.

The checkout's own `rootfs/` is a development tree (games, Android state) and is
not what gets installed. Android runtime provisioning has its own contract; see
the [Android guide](Android/ANDROID_RUNTIME.md).
