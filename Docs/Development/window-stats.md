# Window stats reference

Statistics are **opt-in**: a game window shows only the game's own title until you ask for them.
In Asgard, only the main app gets stats. The microG settings and sign-in windows and background services skip them.
`--window-stats` (alias `--window_stats`) turns them on in the default layout. `--window-stats-mode MODE`
(or `--window-stats-mode=MODE`) picks a layout and turns them on:

| Mode | Name | Window title | In-window overlay |
|---|---|---|---|
| 1 | `minimal` | statistics | no |
| 2 | `normal` (default) | statistics | yes |
| 3 | `overlay` | the game's own | yes |

In the environment, `BIFROST_WINDOW_STATS=1` turns the statistics on and `BIFROST_WINDOW_STATS_MODE`
(`1`, `2`, `3`, `minimal`, `normal`, `overlay`) picks the layout; a mode alone does not turn them on there.
Android apps keep both choices per app (`window_stats` and `window_stats_mode`, see
[per-app settings](Android/ANDROID_APK_REFERENCE.md#per-app-settings)). The emulator name and version come from
[`Include/Bifrost/Version.hpp`](../../Include/Bifrost/Version.hpp).

The display includes the presentation backend, FPS, window size in physical
pixels and total presented frames. On a scaled (HiDPI) display this is the
drawable size, not the smaller logical size the desktop reports. The original game title is retained.
On an **Android window** this is the graphics API the app draws with: `OpenGL ES` or `Vulkan`. Frames handed over as
pixels read `Vulkan` while the app has a Vulkan device, even if it also draws with GL. An app that used neither reads
`Android Surface`.

Experimental hardware fields show the host CPU by name and the current GL renderer name
without CPU/GPU prefixes, emulator session RAM / total system RAM, and emulator
resident VRAM / total dedicated GPU VRAM when available. Both memory fields use
decimal MB (1,000,000 bytes), for example `RAM 400/33567 MB | ... | VRAM 300/8573 MB`; 6144 MB is therefore 5.7 GiB, not 6 GiB.
The CPU name is shortened to the model, the way the panel shows it: `AMD Ryzen 7 5800X3D 8-Core Processor` reads as
`AMD Ryzen 7 5800X3D`, `12th Gen Intel(R) Core(TM) i7-12700K CPU @ 3.60GHz` as `Intel Core i7-12700K`, and
`Intel(R) Xeon(R) CPU E5-2680 v4 @ 2.40GHz` as `Intel Xeon E5-2680 v4`. Both vendors' model lines keep their own words.
The driver-reported device-local heap capacity can be smaller than the physical
memory fitted to the card. System RAM comes from Linux MemTotal, so it may be lower
than installed capacity.

Session RAM is the memory the whole emulator session holds, not only the windowed
process. An Android app counts the processes of its Binder realm that run in its own root filesystem (`--rootfs`,
which the launcher makes anew for each app it starts): the app and its helpers. Anything else counts itself. Descendants of
those processes are included, and the launcher script is not. Each process contributes
its proportional share from `/proc/PID/smaps_rollup` (PSS), so pages they share count
once, and it covers emulator and guest allocations but not the guest's reserved
address space. Asgard's apps share one realm, so two open apps each show their own memory, GPU load and VRAM; the broker
they share (about 50 MB) is in neither figure. What
the kernel moved out to swap is no longer in that figure and follows it from 50 MB on
(`RAM 5000/33567 MB + 2700 MB swap` in the title), counted by the same shares (`SwapPss`).
The kernel leaves swapped-out shared memory (memfds, tmpfs) out of it. With compressed swap
in RAM (zram) that memory still takes some room there. Where `smaps_rollup` cannot be read (an old kernel, a
process that is not dumpable, restricted `/proc`), that process counts its `VmRSS`, which
counts shared pages in full, and its `VmSwap`. A background thread takes this full reading every 5 seconds, because the
read walks page tables (about 37 ms in total for a 2.7 GB game on the development
machine) and holds a lock the guest's `mmap` calls wait for. Every half second between, and throughout a benchmark, it adds what each
process's `VmRSS` and `VmSwap` changed since; the kernel keeps those as counters, so reading them costs almost nothing. Until its first sample,
and if the thread cannot start, the value is this process's `VmRSS`. CPU share remains
this process only.

VRAM usage is sampled once per second from the Linux DRM fdinfo resident VRAM
regions of the same processes that the RAM figure counts. Duplicate descriptors for the same device/client are
counted once; the deprecated `drm-memory-vram` field is accepted as a fallback
without adding it to its resident alias. Numbered VRAM regions are supported.
This measures driver-accounted resident buffer storage for those processes, including
shared buffers, rather than global GPU usage or requested allocations. A buffer
shared across distinct clients may be included in each client's accounting.
EGL's actual DRM render node is matched to the usage counters and to a Vulkan
physical device before summing its device-local heaps; a Mesa GLX renderer query
is a capacity fallback, then amdgpu's own total. When GLX or Vulkan gives no device
identity, the device is the one on which this process holds the most memory. Unsupported
usage counters display `unavailable/total MB`; shared integrated-GPU memory or
unknown capacity displays `unavailable/shared`. These values are discovered at
runtime, without assumptions about CPU/GPU vendor or installed capacity. GPU
names and memory may be unavailable when the rendering device cannot be identified.
Android EGL/OpenGL ES windows with a verified NVIDIA renderer can get whole-GPU VRAM from NVML.

Each display has its own enable and disable switch, which overrides what the mode implies:

- `--window-stats-title` / `--no-window-stats-title`
- `--window-stats-window` / `--no-window-stats-window`
- `--window-stats-overlay` / `--no-window-stats-overlay`

`--no-window-stats` disables all three, explicitly, wherever it appears: a display that was disabled explicitly stays
off when a later `--window-stats` or `--window-stats-mode` turns the rest on, so enable displays individually after it
(`--no-window-stats --window-stats-overlay`). The separate stats window is never part of a mode; enable it on its own.

```bash
./bifrost-emu --window-stats --rootfs "$PWD/rootfs" rootfs/usr/games/neverball
./bifrost-emu --window-stats-mode overlay app.apk
./bifrost-emu --window-stats-window --window-stats-overlay --no-window-stats-title game.elf
```

Environment equivalents are `BIFROST_WINDOW_STATS`,
`BIFROST_WINDOW_STATS_TITLE`, `BIFROST_WINDOW_STATS_WINDOW`, and
`BIFROST_WINDOW_STATS_OVERLAY`. Set a switch to `1` to enable or `0` to disable.
These are cached in `DebugFlags.hpp`; blanket `BIFROST_TRACE` does not enable UI.

FPS is the average of the newest frames that fill half a second, worked out from
the time each one took, and is shown anew twice a second. It starts with the second frame.
While a frame takes longer than those did, the wait counts too, so the rate falls
during a freeze. No frame
for two seconds means idle, with zero FPS; a resumed presentation starts afresh. This measures presentation, not guest instruction throughput or whether
the pixels themselves changed. Menus and repeated frames still count. Title
refreshes are limited to four per second and run when the guest presents or
pumps events. A blocked guest cannot refresh its title; the separate UI continues
to show elapsed time since the last frame and detects idle independently.

The optional UI runs in a separate, re-executed process with its own SDL event
queue and software renderer. It does not drain game events or change guest GPU
state. Closing a stats window leaves the game running. Game-window destruction
closes that window's stats UI. No font files or SDL_ttf are required.

The panel also shows a [benchmark](Android/ANDROID_APK_REFERENCE.md#benchmarks-2026-12-24) (**F9**, or Select and a click of the right stick, in an Android window): a timer while it
records and the result for 20 seconds, above the statistics or alone while they are off.

## In-window overlay

**F10** in an Android window shows or hides the panel while the game runs, whatever the settings below say at its start.

On an **Android window** the overlay is a small half-transparent panel in the window's top-left corner, drawn inside
the window on both Wayland and X11. It uses the window backend's popup layer (the one framework dialogs use,
reserved id `0xFFFF0001`): software-rendered ARGB pixels in a separate layer above every surface that never takes
host input. Nothing is drawn through the guest's GL or Vulkan state, and nothing is added to its framebuffer.
It refreshes at most four times a second for the graph. The frame rate and the readings below change twice a second, so that they can be read.

It is styled after [MangoHud](https://github.com/flightlessmango/MangoHud) and uses the colours of its default
configuration: a 50 percent black panel with rounded corners, white text with a black outline, a coloured label for each
metric, and small units beside the figures. The text is Roboto Medium (Apache-2.0) drawn smooth at any size from outlines
built into the program, so no font files are needed. Its height follows the window: the window height divided by 55,
from 16 to 40 pixels (25 pixels in a 1384-pixel-tall window). The panel shows, from top to bottom:

- the presentation backend (red), the frame rate with `FPS` and the frame time with `ms`; after two seconds without a
  frame, `idle` in amber;
- `GPU` (green), `CPU` (blue), `VRAM` (purple) and `RAM` (pink) rows: the load in percent and the temperature, or the used
  memory and, after a slash, the total. Figures turn amber from 80 percent and red from 95, temperatures at 80 and 90
  degrees Celsius;
- `Frametime` with the lowest and highest time in the graph, and a green line graph of the last 120 frames, 0 to 50 ms from
  bottom to top, the newest frame at the right edge (empty while idle);
- a dim footer: the app's own title, `Emulator` with this process's CPU share, session RAM and swap (`5.0 GB + 2.7 swap`),
  and the session's GPU load and VRAM (left out when the driver does not report them), on up to three lines where the panel
  is too narrow for one, the host CPU by name,
  the shortened GPU name (`llvmpipe` identifies a software renderer) and, on the last line, `bifrost-emu` with its version. A guest that presents through
  Vulkan has no GL renderer string, so the name comes from the host Vulkan loader's device
  (`AMD Radeon RX 9060 XT (RADV GFX1200)`), not the kernel driver (`amdgpu`), which names no card. With a chosen graphics card name
  (`gpu_name`), a line below the card says `Spoofed as` and that name; the title and the separate window add it after the real card.

Text keeps its case. Accented Latin letters print without the accent (`Pokémon` as `Pokemon`), dashes and curly quotes as
their ASCII forms, and other characters as `?`. A title or GPU name too long for the panel ends in an ellipsis, and a title
with nothing the font can show (all CJK, say) is left out. The panel keeps one width whatever the readings are. Values that
cannot be read show `--`. A window plugin without popup layers logs once and keeps the title statistics.

Generic readings come from Linux interfaces, sampled twice a second by a background thread. amdgpu's load figure jumps about, so it is read ten times
a second and averaged. On NVIDIA cards, NVML adds the GPU figures below:

- CPU usage: `/proc/stat`; the process share: `/proc/self/stat`, divided by the online CPU count.
- CPU temperature: the hwmon package sensor by driver (`k10temp`, `zenpower`, `coretemp`, `cpu_thermal`,
  `soc_thermal`, `acpitz`), else a thermal zone (`x86_pkg_temp`, `cpu-thermal`, `soc-thermal`).
- The GPU: the sysfs device of the DRM node this process has open (its `/proc/self/fdinfo` clients; the one with
  the most resident memory), so no GL context is needed. Its hwmon temperature uses the `edge` label, else the
  first input.
- GPU usage: amdgpu's `gpu_busy_percent` (the whole GPU). Without that file, the kernel's DRM client usage
  statistics (`drm-engine-*` times in fdinfo, which Intel and other drivers print): this process's busiest engine
  over the elapsed time and engine count. That is this process's share, not the whole GPU.
- GPU name: the presenting window's GL renderer string, else the host Vulkan loader's device name (one instance
  is created the first time it is needed, and a discrete device is preferred over an integrated one).
- VRAM: amdgpu's `mem_info_vram_*` (the whole GPU), else the emulator's own, as below.
- The emulator's GPU load and VRAM: the DRM clients of every process that its RAM figure counts, from
  `/proc/PID/fdinfo`, on the rendering GPU and each client once, read once a second away from the render path. The title and
  the separate window show this VRAM over the card's total. A card without `mem_info_vram_total` and without a GL context to
  ask (Vulkan) has no total. On NVIDIA's own driver they come from NVML, as below.
- System RAM: `MemTotal` minus `MemAvailable`.

Driver support, honestly: on AMD (amdgpu, an RX 7600) everything was checked against `sensors`, sysfs and
`/proc/meminfo`, and the engine-time path against `gpu_busy_percent` (a running game read about 20 percent by engine
time while the GPU reported 23 to 24). Other drivers are covered by fixture trees and the documented formats only:
Intel (i915, xe) and others should give usage through fdinfo, nouveau, radeon and xe a hwmon temperature; an
integrated GPU usually has no temperature of its own. Software renderers have no GPU device.

On NVIDIA's proprietary Linux driver, an Android window that draws with OpenGL ES, or with Vulkan straight into the window,
can read the GPU's load, temperature and used/total VRAM from the host's `libnvidia-ml.so.1` (NVML) when window stats are on.
That VRAM is labelled `VRAM (GPU)` in the overlay: it includes memory used by other applications and by the driver.

The emulator's own VRAM is what `nvmlDeviceGetGraphicsRunningProcesses` lists for the processes that its RAM figure counts, and
its load the sum of their newest samples from `nvmlDeviceGetProcessUtilization` (no new sample means idle). The title shows
this VRAM over the card's total. When NVML does not list those processes, as in a container with its own process ids, the
overlay leaves them out and the title shows the GPU's figure as `VRAM (whole GPU)`. NVML does not supply power or clocks here.

NVML uses the PCI address of the DRM device backing the current NVIDIA EGL display, or the one the Vulkan device reports
(`VK_EXT_pci_bus_info`, with NVIDIA's own driver only, not Mesa's NVK). It never guesses
GPU 0 or uses a device merely because the process opened it. If the address, library or reading is
unavailable, the NVML reading stays blank. Android windows that get their frames as pixels use the
existing stats path; there is no NVML attribution from a generic pixel upload. The emulator does not
ship NVML or require the CUDA toolkit.

Identity checks are rate-limited. A single host worker samples NVML up to once per second per selected
GPU and keeps only the latest pending request. The window reads a recent snapshot without waiting for
the driver. The NVIDIA path has offline fixture coverage, and a player
reports that the stats work on an NVIDIA card in an OpenGL ES game (2.4.1). The emulator's own GPU load has not been compared with
`nvidia-smi pmon`, and Vulkan windows have not been checked on NVIDIA hardware.

**Other windows** (SDL, GLFW, Vulkan and framebuffer windows of Linux guests) do not get the embedded panel. For
them `--window-stats-overlay` is a desktop HUD in a separate process that shows the same panel, positioned over
the game client area and **not drawn into the guest framebuffer**. An X11 window has no alpha channel, so the
HUD draws the panel over a dark base and trims its corners with the window's XShape bounding region. It requires an X11 game window and XShape input regions to remain
click-through. SDL overlays hide when the game loses focus. Native Wayland positioning is not supported: the
emulator reports that limitation and the independent stats window remains available. For X11 testing on a Wayland
desktop, `SDL_VIDEODRIVER=x11` selects XWayland for an SDL game. Fullscreen compositor stacking and game capture
behavior are compositor-specific; framebuffer dumps do not include the HUD. The separate stats window also shows
CPU and GPU load and temperature.

Presentation hooks cover SDL OpenGL, SDL renderers/surfaces, GLFW OpenGL, the
SDL-backed EGL window, framebuffer/display-proxy windows, and Vulkan swapchains
associated with `SDL_Vulkan_CreateSurface`, plus Android EGL surfaces.
Android counts successful swaps on the rendering thread and refreshes native
window metadata/title on the SDL3 window thread. Destruction resets the frame
clock. SDL3 handles never enter the SDL2 stats APIs. Android window plugins
without metadata operations cannot supply title/placement information. Vulkan counts only successful or
suboptimal presentations, including per-swapchain results. Native guest graphics
paths that bypass these host thunks are not counted.

A first presentation logs `[render] bifrost-emu VERSION: rendering started
(BACKEND)` once per window lifetime by default. `--no-render-log` or
`BIFROST_RENDER_LOG=0` disables it; `--render-log` enables it again.

Validation:

```bash
EMU=build/release-sdl1-gl1/bifrost-emu ./Scripts/Testing/test_window_stats.sh
```

The regression checks the presentation clock, default first-frame logging,
opt-in titles and the layout modes, title renaming, idle detection, native-window
recreation, hardware field formatting and explicit disable switches, plus
`Tests/Unit/window_stats_overlay.cpp` (sensor parsing against fixture `/proc` and
`/sys` trees, overlay text and rendering) and, in
`make test-android-window-backend`, the overlay popup an Android window backend receives.
The SDL probes open real windows unless `SDL_VIDEODRIVER=offscreen` is set. DRM fixtures cover duplicate
clients, multiple devices/regions, legacy aliases, invalid units and overflow,
and zero versus unsupported usage. Optional UI placement and click-through
require a real X11 desktop. Fake EGL and NVML libraries verify multi-GPU matching, unsupported readings, software-frame
attribution and a stalled driver without proprietary libraries or GPU hardware.

Hardware discovery follows [EGL_EXT_device_query](https://registry.khronos.org/EGL/extensions/EXT/EGL_EXT_device_query.txt)
and Vulkan's [physical-device DRM properties](https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceDrmPropertiesEXT.html).
The NVIDIA path uses [EGL_EXT_device_drm_render_node](https://registry.khronos.org/EGL/extensions/EXT/EGL_EXT_device_drm_render_node.txt)
and NVIDIA's [NVML device queries](https://docs.nvidia.com/deploy/nvml-api/latest/api/group__nvmlDeviceQueries.html).
VRAM accounting follows Linux's [DRM client usage statistics](https://kernel.org/doc/html/next/gpu/drm-usage-stats.html),
including device/client deduplication, resident regions, and byte/KiB/MiB input
units. Display units are always decimal MB, matching system RAM.
