# Build, configure and contribute

For people who want to build Bifrost themselves, change its settings, report a bug or send a change. To just install and run
programs, [Install and update](../Players/INSTALL.md) is enough. To use Bifrost from your own program, see [Embedding](EMBEDDING.md).

## Building

| Requirement | Needed for |
|---|---|
| C++20 (GCC 13+ or Clang 18+ with libstdc++ 13+), make, Linux x86_64 | Everything (required) |
| x86-64 CPU with SSE4.1 and FMA3 | The JIT (`--no-jit` runs on any x86-64 CPU, much more slowly) |
| SDL2 development headers (`./Tools/Fetch/fetch-sdl2-headers.sh`) | Framebuffer, guest SDL2 and GL thunks |
| SDL3 ≥ 3.2 headers and runtime | Android host windows |
| FFmpeg libavcodec/libavutil/libswscale development files | Android host media decoding (`USE_MEDIA=1`, default) |
| AArch64 cross toolchain (`./Tools/Fetch/fetch-musl-toolchain.sh`) | Building guest test programs |

`make deps` installs all of these except the cross toolchain, using apt, dnf, zypper or pacman
([what has been checked](../Players/SUPPORT.md)).

| Command | Builds |
|---|---|
| `make bootstrap` | Host packages, the emulator and Asgard, installed under `~/.local` or `PREFIX` |
| `make` | Default; auto-detects SDL2 and enables host GL/EGL thunking |
| `make USE_SDL2=1 USE_SDL3=1 USE_THUNK_GL=1` | Android SDL3 windows plus guest SDL2/GL thunks |
| `make USE_SDL2=0 USE_SDL3=0` | Headless build |
| `make USE_MEDIA=0` | No host media decoders; Codec2 advertises no host codecs |
| `make debug` | Sanitizer build at `build/debug/bifrost-emu-dbg` |
| `make lib` | `libbifrost.a` for [embedding](EMBEDDING.md) |
| `make frostlib` / `make lib-frost` | Standalone `libfrostjit.a` ARM64 CPU library (`frost::CPU`, no OS layer); `lib-frost` also copies it to `./libfrostjit.a` |
| `make test-frost-cpu` | Host test for `libfrostjit.a` (links only that archive) |

The host executable, static library, plugins and C++ test drivers use C++20. Use the same compiler
and standard library throughout a build (for example, `export CXX=clang++`). If you supply your own
`CXXFLAGS`, keep `-std=c++20`; the build checks the selected mode and `<span>` before compiling
objects. The language requirement does not apply to guest code or to C clients of the public C API.

Each configuration gets its own `build/release-sdl*-gl*` directory; the default
release binary is also copied to `./bifrost-emu`. `make clean` removes them all.
Guest test programs build with `make setup-tests`, or one at a time with
`make cross SRC=Tests/Apps/my_test.c OUT=Tests/Apps/my_test.elf`.

### The installer AppImage

```bash
Tools/AppImage/build-appimage.sh    # writes build/appimage/Bifrost-Installer-<version>-x86_64.AppImage
```

It needs Docker and `appimagetool`, plus what `make android-provision` needs. The emulator, SDL3, a small Java runtime,
`debugfs` and `readelf` are built in an Ubuntu 24.04 container. The container uses Git to apply Bifrost's bundled SDL3
patches; people who run the installer do not need Git. The AppImage still runs on glibc 2.38 with GCC 13's C++
library (Fedora 39, Ubuntu 24.04, Debian 13 and later): the build stops if anything it carries needs newer versions, or if
the emulator came out without its SDL3 window code. The emulator is built with `USE_MEDIA=0`: the LineageOS image decodes video itself, and
FFmpeg's libraries are named differently on each distribution. The launcher and the Android adapters are built on your
machine. The AppImage also carries Python 3.12 with PySide6 for its window and the app library. It never carries PyQt6,
which is GPL.

Its `licenses` folder has the license of everything it carries, with links to the sources, and the installer copies that
folder to `share/bifrost/licenses`. The build collects the licenses of Ubuntu's packages by itself. If you add something from
elsewhere, add its license in `build-appimage.sh` too.

If Docker's package downloads are slow, build that part in an Ubuntu 24.04 distrobox instead. Install the packages
`Tools/AppImage/build-in-container.sh` lists in it once (it prints the `apt-get` command for any that are missing), then:

```bash
APPIMAGE_DISTROBOX=NAME Tools/AppImage/build-appimage.sh
```

The emulator and Asgard come from `HEAD`, so commit first. The script refuses to run if `Guest/Android`, `Scripts/Android`
or `Tools/Android` have uncommitted changes. The LineageOS image isn't in the AppImage: the installer downloads it.

## Testing

```bash
make check            # standard suite (benchmarks included)
make check-quick      # without benchmarks
make check-nojit      # quick suite under the reference interpreter (a test mode, not a way to run programs)
make verify           # for JIT changes: replay JIT blocks against the reference interpreter
make ci               # local correctness gate (generated files, APIs, both engines)
./Scripts/Testing/run_tests.sh --strict --filter "sig|brk|pipe"   # by name
```

Missing fixtures fail strict mode, and environment skips (exit 77) stay visible. Results, history and fixture licensing are in the
[test guide](TESTS.md) and the [third-party notes](../Project/THIRD_PARTY.md).

## Configuration

Settings come from a TOML file, environment variables and flags:

```bash
./bifrost-emu --config bifrost.toml my_app.elf   # use a config file
./bifrost-emu --print-config                     # show effective settings

BIFROST_ROOT=/path/to/rootfs    # guest root filesystem
BIFROST_JIT_VERIFY=1            # JIT vs interpreter divergence check
BIFROST_SYSCALL_TRACE=1         # trace syscalls
BIFROST_DYNLINK_TRACE=1         # trace the dynamic linker
BIFROST_THUNK_TRACE=1           # trace host GL/audio/display calls
```

Useful switches:

- `-d` traces every instruction.
- `--no-jit` forces the reference interpreter. It is slow: use it for debugging, or on a CPU without SSE4.1 and FMA3.
- `--window-stats` shows FPS and load statistics (see [window stats](window-stats.md)).
- A dynamically linked Linux program runs its own `ld.so` from the rootfs. `--native-ld` picks the deprecated built-in linker instead, for
  [troubleshooting](ROOTFS.md#choose-the-linux-dynamic-linker). Android has its own linker.
- `--jit-disk-cache` reuses eligible Lean translations across launches. Recording adds work on a cold
  launch. [Compare cold and warm runs](PROFILING.md#compare-cold-and-warm-jit-runs) before assuming a speedup.

[`bifrost.toml.sample`](../../bifrost.toml.sample) lists every option. The diagnostic switches are listed in
`External/frostjit/Source/System/Core/CoreDebugFlags.hpp` (JIT, interpreter and guest memory) and `DebugFlags.hpp` (everything else).

## Contributing

1. Fork the repository and follow the existing code style.
2. Build guest fixtures with `make setup-tests`, then run the relevant JIT and
   interpreter checks (`make check-all` for provisioned coverage).
3. For JIT changes, read the [JIT guide](../../External/frostjit/Docs/JIT.md) and run `make verify`;
   report existing verifier failures separately from new ones.
4. Preserve upstream notices for reused code and include validation evidence
   with your pull request. Original contributions, including tests, use the
   0BSD license; reused code retains its upstream license and attribution.

Bug reports help most with the AArch64 binary (or a minimal reproducer), the
exact command line, and the tail of `./bifrost-emu -v -d ... 2>&1`.
