# Melon Sandbox: first frame with an empty or populated JIT cache (2026-12-14)

Melon Sandbox (Android version code 449) ran in a visible Wayland window on a
Ryzen 7 5800X3D and Radeon RX 7600, using the same checkout executable
(`7d3e5522`, binary SHA-256 prefix `b5224136`). Each launch restored the same
isolated app state, offline with Google access off. Cold started with an
empty JIT disk cache. Warm started from a fresh copy of the same 956 MiB
cache recorded by an untimed seed launch. Neither mode cleared the Linux
file cache or shader caches.

The timer starts at the managed launch, after the Binder broker is ready.
A hardware execution breakpoint timestamps the first call to
`window_stats::note_present` from UnityMain in the game process. All six
runs used Android EGL and opened an amdgpu DRM handle. Window-open times come
from the launcher log, polled about every 50 ms. No IBS, `BIFROST_PROF`, or
pixel readback was used in the timing runs.

| Pair (launch order) | Cold first frame | Warm first frame | Saved | Cold / warm window open |
| --- | ---: | ---: | ---: | ---: |
| 1 (warm, cold) | 16.898 s | 14.391 s | 2.507 s | 3.789 / 4.350 s |
| 2 (cold, warm) | 16.441 s | 12.913 s | 3.528 s | 3.470 / 2.849 s |
| 3 (cold, warm) | 16.752 s | 13.332 s | 3.420 s | 3.792 / 3.384 s |

The warm cache won all three pairs. Median time to first presentation was
**16.752 s cold and 13.332 s warm**, a median paired saving of **3.420 s**
(about 20%). The window still waited **10.041 s** before that presentation
in the warm runs, versus **12.971 s** cold. Warm launch 1 spent 0.97 s
verifying installed files; other launches spent about 0.02–0.03 s there.
The first presentation is not a menu-ready milestone, a measurement of
what reached the monitor, or a gameplay stutter result.

## Where the main thread spends its time

Separate cold and warm diagnostic launches used AMD IBS operation sampling
and a host cycle profile on the same GPU and checkout binary. These launches
were instrumented separately and are not part of the timing table. Analysis
covers UnityMain from the window-open marker to its first presentation.

| Samples | Cold JIT cache | Warm JIT cache |
| --- | ---: | ---: |
| IBS operations mapped to translated guest code | 87.7% | 87.7% |
| IBS operations in zlib `inflate_fast` | 10.5% | 10.5% |
| Cycle samples in zlib `inflate_fast` | 7.1% | 6.9% |

The hottest repeatable individual routine was the zlib decompression fast
path (`libz.so`, ELF virtual addresses `0x1159c–0x121ec`). Its translated
blocks do short loads, table lookups and byte stores, with register transfers,
address checks and repeated jumps between blocks. These are candidates for
code generation improvements, not proof of how much time can be removed.
Unity and IL2CPP contribute more in total, spread across many blocks.
The samples do not establish that the JIT compiler, disk cache, or atomic
retries dominate the remaining wait.

Next, compare the emitted code for the inflate loop and test any change
against decompression output before repeating hardware-rendered launches.
Use first presentation as the metric; do not compare the instrumented
launch times against the six timing runs.
