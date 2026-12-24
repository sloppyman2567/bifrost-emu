# Platform and compatibility support

For Android games, check the [install requirements](INSTALL.md#install) and
[game reports](COMPATIBILITY.md). A successful build on a distribution doesn't tell you
whether a game will open a window or play smoothly.

## Current support matrix

| Area | Supported / checked | Limits |
|---|---|---|
| Host | Linux x86_64; pull-request CI builds on Ubuntu 24.04 | Other Linux distributions are not release-gated. Non-Linux and ARM hosts are unsupported. |
| Host compilers | C++20 with GCC 13+ or Clang 18+ and libstdc++ 13+. Ubuntu 24.04 builds checked with GCC 13.3 (AppImage native flags, SDL3 enabled) and Clang 18.1 (headless). | Older compilers and libc++ are not release targets. The [AppImage](../Development/BUILDING.md#the-installer-appimage) still limits imports to GLIBC_2.38 and GLIBCXX_3.4.32. This runtime limit is separate from the source compiler requirement. |
| Other distributions | Older checks on Ubuntu 25.10, Fedora 44 and Debian 12/13 predate the move to C++20. | They don't verify current builds or Android gameplay. Debian 12's stock Python 3.11 is too old for Asgard. The full bootstrap hasn't been confirmed end to end. |
| Guest | Linux AArch64 LP64 ELF applications | AArch32 and full-system/kernel emulation are unsupported. |
| Static libc | musl-linked guest tests via the bundled AArch64 cross toolchain in `make check-all` | This covers the registered fixtures, not every musl version or Linux syscall. |
| Dynamic libc | glibc and musl loader paths exercised by the provisioned full suite; glibc dynamic smoke tests run in PR CI | Dynamic Linux programs use [the ELF's own interpreter](../Development/ROOTFS.md#choose-the-linux-dynamic-linker) by default, with matching AArch64 libraries in the rootfs. The deprecated built-in linker is available for troubleshooting via `--native-ld`. Host x86_64 libraries are never guest code. |
| JIT/interpreter | Focused guest regressions run in both modes; JIT differential runs use `make verify` | JIT verification has documented limits for calls, syscalls, and memory side effects. Keep output checks in guest tests. |
| SDL/GL/Vulkan | Optional SDL2/GL host build; thunk tests run when the host display and driver are available | CI has no display: most GL and Vulkan tests run on SDL's offscreen driver and Mesa's software drivers, while the GLES/EGL, Wayland, Android surface and SDL Vulkan surface tests skip with exit 77. A skip is not evidence that a graphics path works, and software drivers say nothing about a real GPU. |
| Vulkan texture formats | On a host with BC7 but no ASTC (an RX 7600 on RADV is the one checked), Android apps are told ASTC LDR works and the thunk keeps each ASTC image as BC7, converting the blocks on the graphics card when the upload is submitted, or on the CPU if the card can't (all 14 2D footprints, UNORM and sRGB). Checked 2026-11-08 by a host test, a headless guest test through the thunk on that GPU, and the GPU's own BC7 decode of 2,232 encoded blocks (every mode used, all partitions), which matched an independent decoder exactly. ETC2 and EAC are offered too: AMD's Mesa driver decodes them, and on other cards without them the thunk does and keeps them uncompressed (all ten formats, compared with Mesa's decoder 2026-12-23) | The ETC2 path for other cards ran on an RX 7600 with Mesa's decoder off, not on an NVIDIA card. ASTC is not compared with ARM's reference decoder (multi-partition and dual-plane blocks are checked only for self-consistency) or run on a host with native ASTC, where it should pass through unchanged. Reading back an ASTC or ETC2 image, copying or blitting an ASTC image, 3D and HDR ASTC, and the GL/GLES path are not covered. If the log says that the CPU converts a batch of texture uploads, loading textures costs a lot of CPU time. `BIFROST_VK_NO_ASTC=1` turns the ASTC conversion off, and the app setting **Decode ETC2 textures on the GPU** the ETC2 one. |
| Steam Deck | Subway Surfers runs in Desktop mode and in Game Mode. See [game reports](COMPATIBILITY.md) for performance. | It's the only game recorded in Game Mode so far. Updating Bifrost in Game Mode works too, checked with 2.3.0. You can [add Asgard or a game to Steam](ANDROID_APK.md#steam-shortcuts) from the library. |
| Host CPU features | FrostJIT checks for SSE4.1 and FMA3 with AVX enabled by the OS. | If the JIT refuses to start, try `--no-jit` for the slower interpreter. Old hardware hasn't been verified. |

<a id="android-scope-and-v20-plans"></a>

## Android support

Asgard installs signed APKs and split packages. It runs Android apps with the bundled
Android 15 framework, ART and Bionic. Apps that ship only 32-bit native libraries won't run.

- **Games:** [Compatibility](COMPATIBILITY.md) lists the versions people tried and where they ran into trouble.
  Run `asgard compat` for the [records](../../Scripts/Android/compatibility.json) bundled with your install.
  Reaching a title screen doesn't count as playable.
- **Sign-in:** Asgard uses microG. A Google sign-in can work even if Play Games or a device
  integrity check fails. See [Google account](ANDROID_APK.md#google-account).
- **Graphics and media:** Android windows need SDL3. Vulkan games draw on their window; a
  picture that goes to another part of the app instead is still copied by the CPU. See the table above
  for texture conversion limits. Codec support is partial. HDR, host mDNS and the full Android Settings
  app aren't supported.

For implementation details, see the [runtime contracts](../Development/Android/ANDROID_RUNTIME_REFERENCE.md),
[APK tooling](../Development/Android/ANDROID_APK_REFERENCE.md) and [roadmap](../Project/roadmap.md).

## CI gates

- Every push and pull request builds headless and SDL/GL configurations in
  separate output directories.
- Guest correctness CI compiles fixtures, runs strict unit tests under JIT
  and interpreter modes, runs JIT differential checks, tests the host APIs,
  and exercises dynamically linked glibc fixtures against an AArch64 sysroot.
- A weekly or manually triggered job runs the provisioned full suite with
  strict fixture requirements, on a host with no display, GPU or sound. The
  separately downloadable iperf3/coreutils bundle and `xwayland_wire`, which
  needs X11 in the rootfs, are reported as explicit skips when absent.
- `make ci` runs the local guest-correctness gate. The GitHub workflow also
  builds both host feature configurations. `make check-all` provisions and
  runs the full local suite.

When a configuration is not listed as checked above, report it as unverified
and include the host, compiler, guest libc, and relevant feature flags with
any compatibility report.
