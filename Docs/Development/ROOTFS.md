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
whatever the prefix. A rootfs next to the executable or under its prefix can take
precedence over a new per-user rootfs. To select 2.44 explicitly, install it with
`--glibc-2.44` and use `--rootfs-profile glibc-2.44`. Missing interpreters are
reported without falling back to the built-in linker.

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
what lets the default guest `ld.so` find its libraries. Every other path, and every
write, goes to the host as before; with `--rootfs` the whole sandbox applies instead.

### Host-backed libraries

Under the built-in linker, a rootfs may hold real AArch64 Mesa (`libEGL.so.1`, `libGL`, `libGLESv2`,
`libwayland-*`, `libgbm`, `libvulkan`), but those sonames still bind to the host GL/display thunks, so graphical
programs behave the same with or without a rootfs that has them. A copy the program brings itself (its
RUNPATH/RPATH, `LD_LIBRARY_PATH`) is loaded as guest code, and so is `libX11` (the X11 wire-protocol test needs the
real one). Audio libraries load their real copy when the rootfs has one. With the guest linker (the default), an
available real library is used before a host-backed stub. A rootfs without the real library falls back to the thunk; the thunk's OpenAL
is a small stub, which is why Linux games need the `games` profile below.

## Installing one

```sh
bifrost-emu --setup-rootfs                      # default user rootfs: glibc 2.44 and musl (~4 MB download)
bifrost-emu --setup-rootfs --glibc-2.44         # same runtime, separate glibc-2.44 profile
bifrost-emu --setup-rootfs --for ./program      # add the libraries that program is missing
bifrost-emu --setup-rootfs --games              # profile games with extra shared libraries
bifrost-emu --setup-rootfs --games --rebuild    # replace the games profile, including its base runtime
bifrost-emu --setup-rootfs --toolchain-runtime --profile old-linux  # older SDK-based setup, kept separate
bifrost-emu --setup-rootfs --full               # optional real-world and curl libraries
bifrost-emu --setup-rootfs --uninstall          # remove the user rootfs (add --profile NAME to target a profile)
```

Setup is explicit: launching a Linux program never downloads or upgrades a rootfs. Static Linux programs
don't need one, and Android apps use Asgard's own runtime. The default setup downloads pinned packages
from a Debian snapshot (~4 MB): AArch64 glibc 2.44, GCC runtime libraries and musl. It verifies each size
and SHA-256 before unpacking, never runs the packages' install scripts, and makes no changes to the host libc.
`--no-fetch` requires the checked runtime archives in your `$XDG_CACHE_HOME/bifrost/linux-runtime`
(default `~/.cache/bifrost/linux-runtime`).

The command works from a source build and from installs that include the scripts (`make install`, Debian,
and newly built AppImage installers). The Linux setup command uses the host's Bash and Python 3.9 or newer.
Packages put the scripts at `<prefix>/share/bifrost/setup`; the command
copies them to a writable per-user cache before running. If an older AppImage or standalone binary doesn't
include them, run `bash Scripts/Setup/install-rootfs.sh` from an up-to-date source checkout. No rebuild is required.

By default the install is per user. Use `--prefix DIR` or `--system` for another location; the system path
requires write permission. `make install-rootfs` is offline and uses the invoking user's cached packages.
Prefer the per-user command unless you specifically need a shared installation. The SDK path
(`--toolchain-runtime` or `AARCH64_SYSROOT`) keeps the earlier behavior, including downloading the SDKs
if needed (~235 MB without a cache).

An explicit setup at an existing destination replaces that rootfs after staging and checking both loaders;
it will not replace a nonempty directory that is not a rootfs. To leave your existing default rootfs alone,
add `--profile NAME` or `--glibc-2.44` and select it with `--rootfs-profile NAME` when running a program.
Existing named profiles and saved selections are unchanged. Reinstalling a valid symlinked rootfs replaces
only the link, not its target. A failed final rename restores the old tree or reports the backup location
if rollback also fails. Uninstalling the emulator does not remove rootfs data or downloaded packages.

The libraries `--full` adds are optional: if the Debian mirror fails, the script shows curl's error and a warning and still
installs the rootfs without them. Run `--full` again later to add them. Package versions come from the Debian index.

### Libraries for one program

When a program can't start because a library is missing, Bifrost lists every missing one and the command that adds them:

```sh
bifrost-emu --setup-rootfs --for ./program
bifrost-emu --setup-rootfs --profile games --for ./program   # into a profile
```

It looks the names up in Debian `trixie`'s package lists (about 22 MB each time), then downloads those packages and what they need,
checked like the game libraries below. They go into the rootfs in use, and nothing in it is removed. Without a rootfs it installs the default one first.
If you know the name, `bifrost-emu --setup-rootfs --library libpng16.so.16` adds that library to your own default rootfs.

- It sees the libraries a program starts with, not those it loads later by itself. Having them all doesn't promise that the program runs.
- It can't add parts of the graphics, sound and window system, which come from your PC, or libraries Debian doesn't have, such as an old
  `libssl.so.1.1`. It says so, and adds the others.
- Bifrost's stand-ins for your PC's libraries don't have every function. FluidSynth, for example, doesn't start because one ALSA function is missing.
- Debian's libraries need glibc, so programs built for musl only get the list.
- The packages are recorded in `etc/bifrost-program-libs.txt`. Building the rootfs again (a plain `--setup-rootfs`, or `--rebuild`)
  drops them; run the command again then.
- It doesn't touch a root you chose with `--rootfs` or `BIFROST_ROOT`.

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
If a game is missing `libcurl.so.4`, check that the games profile is installed and selected:

```sh
bifrost-emu --setup-rootfs --games
bifrost-emu --rootfs-profile games ./game
```

### Choose the Linux dynamic linker

For a dynamic Linux program, `bifrost-emu ./program` runs the exact ELF interpreter named in
`PT_INTERP`, including after guest `execve`. It reads the matching libraries from the guest rootfs,
whether automatically found or selected with `--rootfs` or `--rootfs-profile`. If the interpreter is
missing or invalid, Bifrost reports the failure rather than switching linkers. Static Linux programs
keep the same startup path, and Asgard still uses Android's Bionic linker.

`--guest-ld` still explicitly selects the default. `--native-ld` runs the initial image with the
deprecated built-in linker for troubleshooting; it does not support executing a new dynamic image
through guest `execve`. Omitting the switch restores the default. A missing guest library can still
use an in-memory [host-backed stub](#host-backed-libraries) where supported.

With the games profile, dhewm3 ran for two minutes under each linker without input. Neverball ran in an earlier test,
but the later `--rootfs-profile games` run lacked `libudev.so.1` for `libopenhmd`, which `--for` now adds. vkQuake crashed at
startup under `--guest-ld` before its worker-stack fix; that run wasn't repeated afterward. See
[remaining linker work](../archive/roadmap-2026-12-29.md#linux-games).

## Contents

`lib/` and `lib64/` (glibc and musl loaders, libc, libm, libgcc_s, NSS modules),
`usr/lib/` (libstdc++, gconv), `etc/` (passwd, group, hosts, nsswitch,
`ld.so.cache` for `--guest-ld`, the installer's timezone), `bin/sh` when
`Tests/Apps/toybox` exists, empty `tmp`/`proc`/`dev`/`sys` mountpoints, and
Android-style `/system`, `/vendor`, `/data`, `/sdcard` scaffolding.

The checkout's own `rootfs/` is a development tree (games, Android state) and is
not what gets installed. Android runtime provisioning has its own contract; see
the [Android guide](Android/ANDROID_RUNTIME.md).
