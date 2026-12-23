# Source layout

Bifrost is an AArch64 Linux user-mode emulator for x86_64 Linux hosts. Guest
instructions run through FrostJIT or the reference interpreter; both share
the emulator's memory, signal, syscall, loader and host-service implementations.

## Overview

```mermaid
flowchart LR
    APK["Android APK"] --> Asgard["Asgard: install and launch"]
    Asgard --> Loader["Guest ELF loader"]
    ELF["ARM64 Linux program"] --> Loader
    Loader --> Decoder
    Decoder --> IR["IR translator<br/>+ passes"]
    IR --> JIT["FrostJIT<br/>x86_64 codegen"]
    Decoder --> Interp["Reference interpreter"]
    JIT <-->|"fallback, verify"| Interp
    JIT --> Sys["Syscalls + Yggdrasil VFS"]
    Interp --> Sys
    JIT --> Thunks["GL / Vulkan / SDL / audio thunks"]
    Interp --> Thunks
    Sys --> Host[("x86_64 Linux host")]
    Thunks --> Host
```

Asgard installs APKs and prepares the Android runtime before the emulator
loads the Android guest executable. A Linux ELF can launch directly, without Asgard.
The JIT and interpreter can both dispatch guest syscalls and call host thunks.
A guest rootfs is not a security sandbox; see [guest trust](../Project/SECURITY.md#guest-trust).

FrostJIT and the reference interpreter also form a standalone ARM64 CPU library
(`libfrostjit.a`, `frost::CPU` in `External/frostjit/Include/FrostJIT/FrostCPU.hpp`). It needs no
Bifrost OS layer. Sibling vCPUs share guest memory and report their own exits for
supervisor calls, breakpoints, faults and halts. See the [JIT guide](../../External/frostjit/Docs/JIT.md#standalone-cpu-library).

## Where to start

| Responsibility | Directory and entry points |
|---|---|
| CLI and configuration | `Source/Main.cpp`, `Source/System/Core/Config.cpp` |
| Emulator startup and lifetime | `Source/System/Core/Emulator/`: `Lifecycle.cpp`, `ElfLoading.cpp`, `GuestStartup.cpp`, `Android.cpp`, `ThunkWiring.cpp`, `GuestTimers.cpp` (POSIX timers) |
| Guest signals and waiting | `Source/System/Core/Signals.cpp`, `BlockingSyscall.*` (host calls that wait, without losing a signal that arrives just before) |
| Decode and reference execution | `External/frostjit/Source/Interpreter/Decoder/`, `Core/` (`Interpreter.hpp` entry points), `FloatSIMD/` |
| Host-native `memcpy`/`memmove`/`memset` | `Source/System/Core/NativeLibc.cpp` (registry and host routines; the header `NativeLibc.hpp` is the core's), `Source/System/Loader/DynamicLinker/Symbols.cpp` (symbols), `External/frostjit/Source/FrostJIT/Compiler/CallHelpers.cpp` (`emit_native_libc_entry`); see the [JIT guide](../../External/frostjit/Docs/JIT.md#host-native-memcpy-memmove-and-memset) |
| LL/SC exclusive monitor | `External/frostjit/Source/System/Core/ExclusiveMonitor.hpp` (shared by the interpreter, the JIT helpers and `External/frostjit/Source/FrostJIT/CodeGen/Integer/Atomics.cpp`) |
| JIT pipeline | `External/frostjit/Source/FrostJIT/`: `IR/`, `Compiler/`, `CodeGen/`, `RegisterAlloc/`, `Backend/`, `Runtime/`, `Carry/` ([hot-block promotion](../../External/frostjit/Docs/JIT.md#lean-first-carry-when-hot), branch profiles and loop reports); `Compiler/SideExit.cpp` is the mid-block CBZ/CBNZ exit, `Compiler/RegisterPassing.cpp` the guest registers handed along chain edges in host registers |
| Guest address space and mappings | `External/frostjit/Source/System/Memory/`: `Memory.cpp` (mapping index, access, file backing), `Allocation.cpp`, `Discard.cpp` (madvise, userfaultfd), `HostUserfault.cpp` (the host kernel's userfaultfd behind it) |
| ELF and dynamic linking | `Source/System/Loader/ElfLoader.cpp`, `DynamicLinker/` |
| Linux syscall dispatch | `Source/System/Syscalls/Syscalls.cpp`; families in `Files/`, `Process/`, `Memory.cpp`, `Time.cpp`, `Compatibility.cpp`; Bifrost-private calls in `HostCalls/` |
| Guest tracing | `Source/System/Core/GuestDebugger.*`: fork-family task ownership, cooperative ptrace stops, memory/regset commands, wait events and related-task procfs status |
| Guest filesystem and devices | `Source/System/VFS/`: `VFS.cpp`, `HostPaths.cpp`, `Nodes/`, `Pseudo/` |
| Android runtime integration | `Source/System/Android/`: `Binder/`, `Media/` (realm codec services, Goldfish media transport, host decoders), `Properties/`, `Services/`, `Surface/`, `Window/` (SDL3 window backend, `WheelGestures`, `PadCursor`); guest-side code lives in `Guest/Android/` |
| Guest-side code | `Guest/Android/` Bionic adapters, launchers and managed framework; `Guest/VDSO/` vDSO source |
| Graphics and display | `Source/System/Graphics/`: `Display/`, `Input/`, `Thunks/`, `TextureCodec/` (ASTC to BC7, ETC2 to RGBA8) |
| Host audio and API forwarding | `Source/System/Audio/Audio.cpp` (the mixer, with `StereoDownmix.hpp`, `StreamResampler.hpp` and `StreamDeclick.hpp`), `AudioThunk/` |
| Embedding interfaces | `Include/Bifrost/` C++ API, `Source/System/API/` C API and native bridge |
| Standalone CPU library | `External/frostjit/Source/FrostCPU/`, `External/frostjit/Include/FrostJIT/` (`FrostCPU.hpp`, `frost_cpu.h`): each `frost::CPU` has private registers and events, and siblings share guest memory and FrostJIT. `make frostlib` / `make lib-frost` builds `libfrostjit.a`, `make test-frost-cpu` runs its host test, and `make test-frost-run` runs the JIT fixtures on `frost-run` (`External/frostjit/Tests/FrostRun/`), a static-program runner on the public API |

Paths in this table are relative to the repository root. Headers that describe
an implementation live beside it under `Source/`; public C++ headers live in
`Include/Bifrost/`. C/C++ includes use paths relative to `Source/` or `Include/`,
for example `FrostJIT/Compiler/FrostJIT.hpp` and `Bifrost/Emulator.hpp`.
`Include/Generated/` contains committed generated tables, not hand-written APIs.

## FrostJIT

Read [the JIT guide](../../External/frostjit/Docs/JIT.md) before changing the compiler or JIT-facing decoder.
`Compiler/BlockAnalysis.cpp` predicts fallback boundaries, scans candidate
inline leaves and decides whether a successor overwrites NZCV first; `BlockCompiler.cpp` runs the stages of a translation and
publishes the result. `BlockFormation.cpp` decides which guest instructions a block holds, `BlockPrologue.cpp` and `BlockEpilogue.cpp`
emit its entries and exits, and `BlockBuild.hpp` is what the stages share. `BlockFrame.cpp` sizes the scratch frame and selects vector or scalar FP caching before the prologue.
`LeanPrescan.hpp` holds the per-op plan Lean makes for a block before compiling it (fold requests, pin plan) and
`LeanPrescan.cpp` the scans that fill it. `VerificationStores.cpp` collects store footprints for differential
replay (only under `BIFROST_JIT_VERIFY`). IR construction and optimization are in `IR/Builder.*` and
`IR/Passes/`; translation is in `IR/Translate/`. `IR/Ops.def` lists every IR operation, one row each, with what its fields
hold and what the passes may assume about it; `IR/OpInfo.hpp` makes the `IROp` enum and a lookup table from it. `IR/IR.hpp`
declares `IRInst` and includes the typed parameter structs
(`IR/Parameters.hpp`) and their inline factories/readers (`IR/Factories.hpp`).

FrostJIT calls its host only through `Runtime/Host/ExecutionContext.hpp` (guest memory, one
interpreter step, syscalls, signals, halt and cache invalidation, native helpers and JIT
lifetime). Bifrost's `Emulator` implements that interface with Linux and Android behaviour;
the standalone `frost::CPU` uses a shared address space and per-vCPU exits. Three process-wide
hooks (`Runtime/Host/HostHooks.hpp`: crash report, fault-trace slot, translation timing) are defined at
link time by Bifrost and by `External/frostjit/Source/FrostCPU/`. Files under `External/frostjit/Source/FrostJIT/` do not include
`System/Core/Emulator.hpp`, and the core as a whole includes only its own headers
(`make core-include-check`). `Runtime/Host/FrostRuntime.cpp` holds the context-only bridge functions,
`Runtime/Dispatch/CallHelper.cpp` owns `jit_call_helper` and `Runtime/Profiling/RuntimeSampler.cpp` the BIFROST_PROF sampler;
Bifrost's `Source/System/Core/Emulator/JitBridge.cpp` keeps only Emulator-specific methods. The interpreter entry points in `Interpreter/Core/Interpreter.hpp`
also take an `ExecutionContext`, and `CPU.hpp` includes neither `Memory.hpp` nor the debugger
header.

`CodeGen/Integer/` and `CodeGen/FloatSIMD/` emit operation families, including
the `FloatSIMD/SIMD/` subdirectory. `Backend/X86Emitter.cpp` encodes host
instructions; `RegisterAlloc/RegisterAllocator.cpp` manages scalar homes and
spills. `Runtime/` has a folder each for finding and running blocks (`Dispatch/`), translated code in memory
(`CodeCache/`) and on disk (`DiskCache/`), measuring (`Profiling/`), and what FrostJIT and its host ask of each other,
with fault recovery and forks (`Host/`). Code outside `External/frostjit/Source/FrostJIT/` uses a JIT only through
`Runtime/Host/EmulatorBridge.hpp` (free functions and an owning pointer); `Compiler/FrostJIT.hpp`
is private to the JIT, so changing it rebuilds only the JIT. The class inherits its state in parts, one header per subject; the list is
at the top of that file. `Runtime/CodeCache/Compilers.cpp` lets several threads
translate at once, `Runtime/CodeCache/GrowingTables.hpp`, `Runtime/CodeCache/CodeIndex.hpp` and `Runtime/CodeCache/PcFilter.hpp`
hold the containers of the block tables and `Runtime/CodeCache/SpinWait.hpp` the short
waits, `Runtime/CodeCache/CodeRecycling.cpp` reuses the oldest code chunks when the cache fills,
`Runtime/CodeCache/Generations.*` holds the epoch that says when no thread can run retired code and replaces
a cache that cannot recycle, and `Runtime/DiskCache/CacheRecorder.*` (the background thread that records), `Runtime/DiskCache/CacheRecording.cpp`
(recording, proof compile, install) and `Runtime/DiskCache/PersistentCache.*` (on-disk store) form the
experimental cross-launch translation cache. `Runtime/Profiling/SampleProfile.*` is the `BIFROST_PROF` sampler's report:
per-thread sample rings and a registry of each block's entry, body, exit and cold code. `System/Core/WaitProfile.*` is its
other half: per-thread time inside guest syscalls by kind. `System/Core/TracyProfile.*` is the optional Tracy timeline
(`make USE_TRACY=1`): zone macros that expand to nothing in a normal build, and the rule for when Tracy starts.

## Host adapters and the dynamic linker

Large host adapters are divided by the APIs or protocols they implement:

- `Audio/AudioThunk/`: lifecycle and export registration in `AudioThunk.cpp`,
  dispatch, stream queue/callback helpers in `Streams.cpp`, then SDL, ALSA,
  Pulse, OpenAL, OpenSL and AAudio backends.
- `Graphics/Thunks/GraphicThunk/`: lifecycle and registration in
  `GraphicThunk.cpp`, generic dispatch, special policies, floating-point ABI
  handling, callback bridges, the guest-visible ES extension list
  (`ExtensionFilter.cpp`) and Android gralloc-buffer EGL images
  (`AndroidBufferImages.cpp`).
- `Graphics/Thunks/DisplayThunk/`: lifecycle and registration in
  `DisplayThunk.cpp`, generic dispatch, proxy calls, Wayland forwarding,
  Vulkan dispatch and Vulkan staging, `VulkanAstc.cpp` (ASTC images kept as BC7 on hosts
  without ASTC, transcoded by compute shaders or on the CPU; hooks chosen per symbol at registration) and `VulkanExtensionRoutes.cpp`
  (core commands newer than the guest's instance, called through the device's enabled
  extension).
- `Graphics/TextureCodec/`: the ETC1/ETC2 decoder (CPU, and as an OpenGL ES compute shader that `GraphicThunk/EtcTextures.cpp` runs), the ASTC LDR decoder, the BC7 encoder and the strip transcoder
  with its cache (see its `AGENTS.md`), and their GPU versions in `Shaders/` (compiled into
  `Include/Generated/TextureCodecSpirv.hpp`); no Vulkan or guest types.
- `Graphics/Display/DisplayProxy/`: SDL window/handle ownership in
  `HostWindow.cpp`, X11 forwarding, Wayland object/lifecycle handling, Wayland
  marshalling and Wayland event listeners. These files implement one
  `DisplayProxy` class and share its state; splitting does not create separate
  display instances.
- `Core/Emulator/ElfLoading.cpp` selects the linker. Dynamic Android programs use Bionic's
  `linker64`. Dynamic Linux programs [run their ELF interpreter by default](ROOTFS.md#choose-the-linux-dynamic-linker),
  using the `PT_INTERP` path from the guest rootfs, including on guest `execve`
  (`Syscalls/Process/Exec.cpp`). `--native-ld` opts into the deprecated built-in
  linker for the initial Linux launch only. Static Linux ELFs without
  `PT_INTERP` don't need a guest dynamic linker.
- `Loader/DynamicLinker/`: parsing, library search/loading, symbol lookup,
  relocations, linking, dlopen, stubs that name missing functions, glibc patches,
  ld-linux shims and thread TLS.
- `Loader/RootfsDiscovery.cpp`: the library root (`BIFROST_ROOT`, else the selected
  rootfs profile, else a default rootfs next to the executable or in the user/system
  data directories) and `--rootfs-list`.
- `Loader/RootfsSetup.cpp`: `--setup-rootfs`, which runs the checkout's `install-rootfs.sh`.
- `Loader/GuestLibcSymbol.cpp`: finds symbols in the libc and `ld.so` a guest `ld.so`
  mapped (`--guest-ld`), for the thread flag and TLS of emulator-created threads.

## Syscall families

`Syscalls/Syscalls.cpp` tries each family handler in turn; families own
disjoint syscall numbers, so order affects only lookup cost. Frequent calls, including raw clock reads and process
and thread identity queries, go straight to their family after the common signal, hook and tracing checks.

- `Files/`: `FileSystem.cpp` dispatches `Descriptors.cpp` (fd I/O, dup,
  fcntl, sync), `Paths.cpp` (open/mkdir/rename/link/chdir/mount), `Metadata.cpp`
  (stat, getdents, chmod/chown, utimensat) and `Transfer.cpp` (splice,
  sendfile); shared helpers are in `FilesInternal.hpp`. `EventIO.cpp` owns
  epoll/eventfd/timerfd/poll/inotify/signalfd, `Sockets.cpp` the socket calls
  and `Ioctl.cpp` ioctl.
- `Process/`: `Process.cpp` dispatches scheduling, identity, wait and exit;
  `Threads.cpp` (clone/futex) and `Signals.cpp` are separate families.
- `Memory.cpp`, `Time.cpp`, `Compatibility.cpp` (newer or rarely used calls).
- `HostCalls/`: Bifrost-private numbers from 0x1000 — API thunk dispatch and
  adapter export lookup (`Thunks.cpp`), the Android launcher window/input/audio
  ABI (`Android.cpp`) and dynamic-linker services (`DynamicLinker.cpp`).

## Guest code

Code under `Guest/` is compiled for, or runs inside, the guest:

- `Guest/Android/Include/`: freestanding Bionic and NativeActivity headers.
- `Guest/Android/Adapters/`: Bionic adapter libraries (EGL, surface, AAudio,
  OpenSL ES, assets, log, Activity window, managed looper, the preloaded Java Binder attach) built by
  `Tools/Android/build-android-adapters.py`.
- `Guest/Android/Launchers/`: native and ART launch executables.
- `Guest/Android/Managed/`: the managed launcher dex (`ManagedLauncher.java`,
  `ActivityProbe.java`) and its in-process framework services in
  `Framework/`, built by `Scripts/Android/android_managed.py build`.
- `Guest/Android/Probes/`: standalone framework probe classes.
- `Guest/VDSO/`: AArch64 vDSO source; its linked image is embedded as
  `Source/System/Loader/VdsoBytes.h`.

Subsystem `*Internal.hpp` headers are private implementation details. Keep a
protocol's callbacks and their file-local state together. Splits should follow
responsibilities, rather than an arbitrary maximum line count: a coherent
decoder or syscall dispatch table can reasonably remain large.

## Tools, tests and documentation

| Directory | Contents |
|---|---|
| `Scripts/Android/` | Launch, install, supervise and test Android applications; the desktop library (`android_launcher.py`) and its gamepad control (`android_gamepad.py`); `asgard setup` and what a tree still lacks or has out of date (`android_provisioning.py`); the warning when an installed Asgard and the emulator are different builds (`android_pairing.py`) |
| `Scripts/Testing/` | Guest suite, JIT verification and focused compatibility checks |
| `Scripts/Setup/` | Rootfs and runtime setup, fixture download orchestration, host package and tool detection (`install-deps.sh`, `find-host-tools.sh`) |
| `Scripts/Bench/` | Benchmark runner |
| `Tools/Android/` | Android provisioning and adapter builders |
| `Tools/CodeGen/` | Table specifications, generators and consistency checks |
| `Tools/Fetch/` | Toolchain/header fetchers, and the SDL3 source build (`fetch-sdl3.py`) |
| `Tools/Reference/` | Independent instruction and reference implementation utilities |
| `Assets/Branding/` | The project icon (`bifrost-emu-icon.svg`) and the 1280×640 GitHub social preview card |
| `Tools/Site/` | The project site (home, install, games, screenshots, changelog and JIT pages, with a collapsible sidebar): `build-site.py` builds it from `Docs/Players/COMPATIBILITY.md`, `Docs/Development/PERFORMANCE.md`, `Docs/Players/SCREENSHOTS.md`, `compatibility.json` and the version into `layout.html` (sidebar) with `home.html`, `install.html`, `games.html`, `screenshots.html`, `changelog.html` and `jit.html` (`.github/workflows/pages.yml` deploys it) |
| `Tests/Unit/`, `Tests/Apps/`, `Tests/Asm/` | Guest fixtures, application probes and assembly tests |
| `Tests/Host/` | Native host checks and Java framework probe sources |
| `External/frostjit/` | The CPU core (FrostJIT, interpreter, guest memory, `frost::CPU`) with its own build file, docs, guest fixtures and `frost-run` runner; see its `AGENTS.md` |
| `ThirdParty/` | Vendored headers, registries and dependencies |
| `Docs/Development/Android/`, `Docs/Apps/`, `Docs/archive/` | Android contracts, per-app notes, and dated history |

Downloaded toolchains and SDKs retain their own internal names, such as
`Tools/aarch64-linux-musl-cross/` and the Android NDK's `include/android/`.
Guest paths such as `/proc`, `/system` and `/data/local/tmp` also retain their
platform spelling. Repository renames must not rewrite those external paths.

The Makefile discovers `.cpp` files recursively under `Source/`. Objects and
dependency files mirror their paths inside each build configuration. A source
manifest triggers relinking after removals or renames; static archives are
created fresh and replaced after success so removed members cannot survive.
SDL/GL and headless builds retain separate directories under `build/`.
The CPU core in `External/frostjit/` has its own build rules in `frostjit.mk`, which the Makefile includes; it
can also build and test on its own (`make -C External/frostjit check`). Bifrost compiles the core's sources
into its own program, except `Source/FrostCPU/` (the standalone `frost::CPU`), which only `libfrostjit.a`
carries. `make core-include-check` compiles the core with only its own include folders.
Generated guest binaries, runtime state and downloaded dependencies are ignored.

## Validation after a move or split

Build both supported host configurations, run `make generated-check`, then run
the guest suite in JIT and interpreter modes. For compiler changes, also run
`make verify`. API, Android adapter and framework probe tests exercise paths
that an emulator-only build does not cover. Rebuild stale ignored guest fixtures
before treating their failures as runtime regressions. Graphics runs need GPU
and display access; audio-only stress tests may intentionally select dummy audio.

See [the test guide](TESTS.md), [Android runtime guide](Android/ANDROID_RUNTIME.md)
and [JIT guide](../../External/frostjit/Docs/JIT.md) for the exact contracts and current validation limits.
