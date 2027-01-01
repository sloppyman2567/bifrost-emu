# Performance

How fast the JIT is on one PC. These numbers are for comparing builds on the same machine. They don't tell you how fast a game will run.

## Image decoding and compression

These December 15 tests compare each optimization with the build immediately
before it. The percentages are median changes within matched pairs. The two
JPEG tests have different baselines, so their percentages can't be added.

| Workload | What changed in FrostJIT | CPU time saved | Where the result differed |
|---|---|---:|---|
| [RGB JPEG](../archive/perf/jpeg-indexed-widening-2026-12-15.md) | Keep indexed widening multiplies in vector registers | 3.98–5.62% | Grayscale results varied by input. |
| [RGB JPEG](../archive/perf/jpeg-st3-2026-12-15.md) | Reuse shuffle masks for three-channel byte stores | 1.27–1.51% | Neither grayscale case improved consistently. |
| [PNG](../archive/perf/png-unsigned-byte-widen-2026-12-15.md) | Keep unsigned byte differences in vector registers | 2.17–3.35% | Both wins used the Paeth filter. Sub and unfiltered controls showed little change. |
| [DEFLATE](../archive/perf/deflate-branch-flags-2026-12-15.md) | Combine AND and flag updates, then preserve flags across eligible loads | 1.42–1.98% | A texture and a source archive improved. Repetitive tiles showed no clear difference. |

The table measures thread CPU time. The isolated [RGB interleave loop](../archive/perf/jpeg-st3-2026-12-15.md)
used 31.32% less CPU per pixel. That loop accounts for only a small part of a full JPEG decode.

In [separate rotate tests](../archive/perf/zstd-rotate-2026-12-15.md),
two hash loops used about 14–25% less CPU time. Whole zstd encode and decode
runs changed by less than 1% in either direction. No game frame times were measured here.

## Compiled workloads, December 14

In [the December 14 comparison](../archive/perf/fresh-2026-12-14.md), FrostJIT led the three Linux JITs
on both matrix sizes and the mixed integer and floating-point loop. On Android, Waydroid's
ARM translator finished the 128×128 matrix batch in **157 ms** versus FrostJIT's **232 ms**.
FrostJIT finished the mixed batch in **172 ms** versus Waydroid's **310 ms**. A newer build
changed some of the Android results: see [the newest comparison](#android-binaries-on-bifrost-and-waydroid).

The report includes native x86-64 controls, run ranges and CoreMark results. The older
measurements below are separate sessions.

## Linux CoreMark at `-O2`, one thread

[Four valid runs per engine](../archive/perf/fresh-2026-12-14.md#linux-coremark-with-matched--o2-flags)
on the Ryzen 7 5800X3D. Every JIT ran the same AArch64 ELF; the native x86-64
reference used the same optimization level and iteration count.

| Runtime | Median iterations/s | Native throughput |
|---|---:|---:|
| Native x86-64 | 38,606 | 100% |
| FrostJIT | 22,673 | 58.73% |
| Dynarmic (fastmem) | 9,805 | 25.40% |
| ARMeilleure (HostMapped) | 6,828 | 17.69% |

A [December 15 rerun](../archive/perf/linux-coremark-2026-12-15.md) of FrostJIT and native, at 400,000
iterations (Dynarmic and ARMeilleure weren't rerun):

| Guest build | Native x86-64 | FrostJIT | Native throughput |
|---|---:|---:|---:|
| `-O2` (`coremark-o2.elf`) | 38,338 | 22,463 | 58.59% |
| `-O3` (`coremark.elf`) | 38,741 | 23,931 | 61.77% |

On [January 1, 2027](../archive/perf/android-waydroid-2027-01-01.md#linux-coremark-one-thread), Bifrost 2.8.1 scored the same within a percent or two, medians of four runs:

| Guest build | Native x86-64 | FrostJIT 1.5.6 | Native throughput |
|---|---:|---:|---:|
| `-O2` (`coremark-o2.elf`) | 38,666 | 22,692 | 58.7% |
| `-O3` (`coremark.elf`) | 38,680 | 23,561 | 60.9% |

On December 18 the `-O3` build ran at 57% to 59% of native in [two sets on a busy desktop](../archive/perf/coremark-and-small-programs-2026-12-18.md).
Run back to back with the December 15 build, the current one was about 4% slower. That's the cost of the check that
lets `stop()`, `alarm` and Ctrl-C end a program stuck in a JIT loop.

The release-candidate results below used a different guest build and can't
show how much faster FrostJIT became at matched flags.

## CoreMark, one thread

CoreMark (December 9, 2026), measured on a Ryzen 7 5800X3D with the CPU governor on `performance`. Each number is the median of three runs of at least ten
seconds, pinned to one core. The development build was measured by itself on December 9. It is rc.3 plus 60 commits, among them twelve host registers
and six-register loop pins. The rc.3, native and QEMU rows were measured on December 3; the rc.2 and rc.1 rows were measured on November 29, taking turns,
while the desktop was in use, and the beta.3 row is from November 25. How it was measured: [rc.3](../../External/frostjit/Docs/archive/JIT-history.md#rc3-measurements-2026-12-03),
[rc.2](../../External/frostjit/Docs/archive/JIT-history.md#rc2-measurements-2026-11-29), [the rest](../../External/frostjit/Docs/archive/JIT-history.md#coremark-native-and-multithreaded-2026-11-25).

| Build | Median iterations/s |
|---|---|
| Native x86_64 (gcc 16.2.1, `-O2`) | 38,688 |
| bifrost-emu after 2.0.0-rc.3 (JIT, development build) | 23,157 |
| bifrost-emu 2.0.0-rc.3 (JIT) | 23,003 |
| bifrost-emu 2.0.0-rc.2 (JIT) | 21,768 |
| bifrost-emu 2.0.0-rc.1 (JIT) | 19,821 |
| bifrost-emu 2.0.0-beta.3 (JIT, headless build) | 14,898 |
| QEMU 11.1.3 user mode (TCG) | 8,028 |

That's 59.9% of native speed and 2.9 times QEMU. It is 0.7% faster than rc.3, which was 5.7% faster than rc.2, which was 9.8% faster than rc.1. Runs differ by a few
percent, and the development build and rc.3 weren't measured taking turns, so the 0.7% shows no change. Older versions of this page used a different build of CoreMark,
so only compare numbers from the same table.

## CoreMark, several threads

**Updated December 16, 2026.** Three matched runs per engine and worker count
on a Ryzen 7 5800X3D. These are total iterations per second across all workers,
with the same CoreMark source and Clang `-O3` on both architectures.

| Threads | Native | bifrost-emu | QEMU | bifrost-emu / native |
|---|---|---|---|---|
| 1 | 44,551 | 23,779 | — | 53.4% |
| 2 | 89,246 | 48,738 | — | 54.6% |
| 4 | 177,258 | 97,452 | — | 55.0% |
| 8 | 347,494 | 182,332 | — | 52.5% |

Against each engine's own one-worker run, eight workers delivered **7.67×**
the throughput in FrostJIT and **7.80×** natively. Each worker used the same
amount of work. Every run passed the CRC checks. The eight-worker FrostJIT
runs ranged from 173,521 to 191,828 iterations/s. QEMU wasn't timed for this
comparison; the one-thread and historical results above used different builds.

[Raw run scores, build fingerprints and native compiler comparison](../archive/perf/linux-coremark-pthreads-2026-12-16.md) ·
[Historical rc.1 multithreaded numbers, including 16 threads and QEMU](../../External/frostjit/Docs/archive/JIT-history.md#coremark-native-and-multithreaded-2026-11-25)

## Cross-engine checks, December 14

For each test, all three JITs ran the same AArch64 binary on one core of the Ryzen 7 5800X3D.
Dynarmic and ARMeilleure used custom Linux harnesses. Compare medians across a row, not with the older runs above.

| Test | FrostJIT | Dynarmic | ARMeilleure | Native x86-64 |
|---|---:|---:|---:|---:|
| [CoreMark](../archive/perf/coremark-2026-12-14.md), `-O3` build, iterations/s (higher is better) | 22,330 | 9,848 | 5,433 | — |
| [64×64 matrix](../archive/perf/fp-mixed-2026-12-14.md#same-c-source-on-both-architectures), ms (lower is better) | 214.67 | 280.48 | 232.11 | 88.87 |
| [128×128 matrix](../archive/perf/fp-mixed-2026-12-14.md#same-c-source-on-both-architectures), ms (lower is better) | 171.68 | 303.80 | 357.74 | 95.06 |
| [Mixed integer and FP](../archive/perf/fp-mixed-2026-12-14.md#mixed-integer-memory-and-floating-point-work), ms (lower is better) | 146.09 | 328.00 | 239.95 | 43.68 |

CoreMark used elapsed time and had no native run in this set. The other rows show warm thread CPU time per batch.
Clang compiled the same C for each architecture, with native vectors limited to 128 bits. These comparisons predate
FrostJIT's grouped fused multiply-adds. See [the separate follow-ups and handwritten loops](../archive/perf/fp-mixed-2026-12-14.md)
for where the results changed and where ARMeilleure led.

## Android binaries on Bifrost and Waydroid

On [January 1, 2027](../archive/perf/android-waydroid-2027-01-01.md), the same ARM64 build of Android CoreMark reached **22,002 iterations/s (66% of native)** on
Bifrost 2.8.1 and **19,239 (57%)** on Waydroid's `libndk_translation`: Bifrost was 14% ahead. JIT regions, which are an option, made no clear difference (22,373).
The two translators use different loaders and Bionic libraries, so this doesn't isolate the JIT.

Three C programs from the same session, in milliseconds (lower is better):

| Program | Waydroid | Bifrost | Bifrost's lead |
|---|---:|---:|---:|
| Mixed: hashing, memory, floating point and vectors | 308.1 | 103.8 | 3.0 times as fast |
| 64×64 matrix products | 224.9 | 179.6 | 25% faster |
| 128×128 matrix products | 155.2 | 145.2 | 7% faster |

Smaller programs, also in milliseconds (lower is better). JIT regions are an option:

| Part | Waydroid | Bifrost | Bifrost, regions on |
|---|---:|---:|---:|
| Small function calls | 2.860 | 2.317 | 1.396 |
| Dictionary lookups | 3.124 | 2.720 | 1.869 |
| Sorting | 4.929 | 3.528 | 2.954 |
| Box2D pile, one step | 10.84 | 8.433 | 8.396 |
| Game menu imitation, warm | 1.463 | 1.056 | 0.884 |
| Game menu imitation, first opening | 10.11 | 7.471 | 7.844 |
| SHA-256 | 14.02 | 10.48 | 9.757 |
| Compressing | 3.188 | 2.740 | 2.657 |
| Taking a free lock | 10.48 | 1.803 | 1.716 |
| Atomic adds | 8.401 | 1.964 | 1.219 |
| 3,000 new functions, first run | 8.817 | 8.975 | 9.033 |
| 3,000 new functions, fourth run | 0.684 | 0.574 | 0.509 |
| 64×64 FP32 product | 0.917 | 1.181 | 1.151 |
| 128×128 FP32 product | 1.203 | 1.317 | 1.286 |
| Eight independent FP32 multiply-adds | 0.634 | 0.995 | 0.994 |
| Vector multiply, then add | 0.541 | 0.902 | 0.905 |
| Marking objects | 0.504 | 0.716 | 0.716 |
| Allocating and freeing memory | 5.585 | 15.22 | 11.62 |

Bifrost was faster in 17 of all 27 programs, and in 19 with regions on. It was ahead in calls, lookups, sorting, physics, hashing, locks and opening a menu for the
first time. Waydroid was ahead on most vector and matrix arithmetic and on allocating memory, where it uses its own native allocator. The 128×128 FP32
product was 40% slower than on Waydroid [on December 25](../archive/perf/android-waydroid-2026-12-25.md#second-race-with-quick-start-the-same-evening), and is 9% slower now. The report has all 27 rows.

Older reports, with other loops: [December 15](../archive/perf/android-frostjit-waydroid-2026-12-15.md) and
[December 14](../archive/perf/waydroid-2026-12-14.md).

In a [separate December 15 comparison](../archive/perf/android-coremark-cache-2026-12-15.md),
using a fresh offline native Bionic control each round, FrostJIT reached **19,031 iter/s** with the disk
cache off, **13,799** while recording and **17,990** on replay. Replay was 5.21% slower than cache-off
by paired median. This measures sustained CoreMark throughput, not launch time or game FPS.

## Mixed Android workload against native

In [24 matched pairs on December 16](../archive/perf/android-mixed-native-2026-12-16.md),
the compiled integer, memory, FP and NEON batch took **148.20 ms** in
FrostJIT versus **41.90 ms** natively. The median paired throughput was
**28.14% of native** (27.91–28.56% across the middle half of the pairs).
Every output matched QEMU. This uses the original Android binaries with
an XMM-only native build, and measures the loop, not a game or its frame times.

## Translating code

How long it takes to translate about 500,000 blocks of code, before and after several threads could do it at once (median of seven runs):

| Threads | Before | 2.0.0-rc.1 |
|---|---|---|
| 1 | 2.49 s | 2.09 s |
| 2 | 3.53 s | 1.09 s |
| 4 | 3.71 s | 0.59 s |
| 8 | 3.99 s | 0.39 s |
| 16 | 4.14 s | 0.41 s |

"Before" is the version just before this change, with Carry already on, not beta.3. Compared with it, starting the Android runtime spends 12% less time translating
and uses 10% fewer CPU cycles. That comparison did not time game launches. The [Melon Sandbox test](#melon-sandbox-startup)
below measured a different change.

## Graphics registration at startup

Bifrost now checks for duplicate graphics functions as it registers them in each library.
The [short process tests](../archive/perf/graphics-startup-2026-12-15.md) measured launch through
exit. With the disk cache off, the dynamically linked Android program went from 75.52 to
70.62 ms. With a merged cache it went from 58.05 to 53.46 ms. These timings include
the program's own work.

## Small programs

Each benchmark with the interpreter and with the JIT in the 2.1.0 development build, pinned to one core (median of three runs, December 18). The JIT times include translating. The [run details](../archive/perf/coremark-and-small-programs-2026-12-18.md) compare them with November 29.

| Benchmark | Interpreter | JIT | Speedup |
|---|---|---|---|
| fib(35) | 7.51 s | 0.054 s | ~139x |
| memcpy 256 MiB | 183 MiB/s | ~12,240 MiB/s | ~67x |
| qsort 100K ints | 4.68 s | 0.061 s | ~77x |
| matrix 256×256 | 11.7 MFLOPS | ~1,227 MFLOPS | ~105x |
| bench_mips (800M instructions) | ~45 MIPS | ~4,219 MIPS | ~93x |

You can run them yourself with `Scripts/Bench/run_benchmarks.py`. The JIT needs SSE4.1 and FMA3, and uses AVX2, SSE4.2, F16C, LZCNT, BMI2, AES-NI, PCLMULQDQ and
SHA-NI when the CPU has them. It doesn't use AVX-512. Notes on single games are on their pages, for example [Doom 3](../Apps/doom3.md).

## Melon Sandbox startup

In [three offline launch pairs](../archive/perf/melon-startup-2026-12-14.md),
the median first frame arrived in 16.75 s with an empty JIT disk cache and
13.33 s with a populated one. A separate profile found zlib decompression
was the busiest individual routine in the wait after the window opened.
Timing began after the Binder broker was ready and ended at Unity's first presentation.
The test compared empty and populated caches only. It did not measure the default cache-off
mode, menu readiness or gameplay stutter.

## Software windows and Solar Smash

Software windows now draw into an Android Surface. In [two comparisons with a local WebView workload](../archive/ANDROID_RUNTIME-history.md#solar-smash-banner-memory-2026-12-15),
the app used less memory with the Surface path, but the size of the difference varied between runs.
The graphics queue still needs buffers. Solar Smash also retained separate Chromium buffers as ads refreshed.

## A made-up game

[`bench_game.c`](../../Tests/Apps/bench_game.c) plays frames of a tiny made-up game and times each part. Microseconds a frame, lower is better:
FrostJIT 1.5.5 on `frost-run`, one core of a Ryzen 7 5800X3D, December 30, 2026. Medians of four runs of 3,000 frames (1,000 in QEMU), taking turns. Clang 23.1.7
`-O2` built both sides, and all of them compute the same checksum.

| Part | Kind of work | Native x86-64 | FrostJIT | QEMU 11.2.0 | FrostJIT's share of native |
|---|---|---:|---:|---:|---:|
| Objects | floating point | 33.3 | 79.3 | 369.5 | 42% |
| Collisions | integers, branches, lists | 141.8 | 342.7 | 1,926.0 | 41% |
| Animation | NEON floating point | 31.3 | 93.0 | 3,508.3 | 34% |
| Script | bytecode, calls through pointers | 59.6 | 145.4 | 1,084.0 | 41% |
| Draw list | memory, text, sorting | 60.6 | 143.1 | 286.4 | 42% |
| Sound and pixels | hot loops of NEON integers | 18.1 | 43.1 | 572.5 | 42% |
| **Whole frame** | | **345.2** | **846.7** | **7,747.7** | **41%** |

That's 9.2 times as fast as QEMU. Regions made little difference to the whole frame (838.4). The first frame, which includes translating the code, took 3.1 ms
against 0.3 ms natively. The sound and pixel loops used to be the weak spot, at 14% of native with FrostJIT 1.5.4. It isn't a real game: it says nothing about FPS.

Built for Android, in Bifrost 2.8.1 and in Waydroid (Android 13, `libndk_translation`), on [January 1, 2027](../archive/perf/android-waydroid-2027-01-01.md#the-made-up-game). The native build ran inside
Waydroid, and each time is the median of five runs:

| Part | Native x86-64 | Bifrost | Waydroid | Bifrost's share of native | Waydroid's |
|---|---:|---:|---:|---:|---:|
| Objects | 34.2 | 75.1 | 85.4 | 46% | 40% |
| Collisions | 141.6 | 332.3 | 362.8 | 43% | 39% |
| Animation | 31.6 | 73.8 | 76.6 | 43% | 41% |
| Script | 54.4 | 102.9 | 145.6 | 53% | 37% |
| Draw list | 64.8 | 120.0 | 135.4 | 54% | 48% |
| Sound and pixels | 16.8 | 32.3 | 309.7 | 52% | 5% |
| **Whole frame** | **343.3** | **738.1** | **1,114.6** | **47%** | **31%** |

Bifrost is 51% faster over the whole frame and ahead in every part, most in the hot loops (9.6 times) and the script (1.4 times). With 2.7.0 the lead was
53%, and with 2.6.0 34%. The first frame took 2.1 ms against 4.0. With regions on, the whole frame took 725.6. The two use different loaders and
Bionic libraries, NDK r30 built the programs at `-O2`, and Bifrost's disk cache was off.

To run it: `make cross SRC=Tests/Apps/bench_game.c OUT=Tests/Apps/bench_game.elf`, then `Scripts/Bench/run_benchmarks.py --bench game`. That builds
it with GCC 11, which writes much slower pixel code than Clang, so don't compare it with this table.

## Game-style kernels

Nine small loops in the shape of game engine code. This is how many times as long they take as a native x86-64 build of the same source, so lower
is better. One core of a Ryzen 7 5800X3D, January 1, 2027, medians of 21 runs taking turns:

| Kernel | Bifrost 2.0.0 | Bifrost 2.7.0 | Bifrost 2.8.1 (FrostJIT 1.5.6) |
|---|---:|---:|---:|
| Animation blending | 8.4 | 8.2 | 7.5 |
| Culling | 11.0 | 6.7 | 6.7 |
| Audio mixer | 6.4 | 5.8 | 5.8 |
| Collision | 4.2 | 4.5 | 4.5 |
| Particles | 3.2 | 2.7 | 2.8 |
| Skinning | 3.0 | 2.7 | 2.7 |
| 4×4 matrices | 3.3 | 2.1 | 2.1 |
| Hash | 1.6 | 1.5 | 1.5 |
| VM loop | 0.6 | 0.6 | 0.6 |
| **Geometric mean** | **3.5** | **3.0** | **3.0** |

The gains came before 2.8: between 2.7.0 and 2.8.1 the differences are within the noise, also for animation blending, whose runs vary by 13%. With JIT regions
on, the mean is 2.9. On December 4 it was 3.9, with culling the worst at 13.

Clang 23.1.7 built both sides with `-O3 -ffp-contract=off`, the native one for x86-64-v3, which has AVX2. Without AVX2, native animation blending takes as long
as FrostJIT does. Each loop runs 50 frames to warm up and is then timed for 300, so translating isn't included, and all results are equal. They aren't real
games and say nothing about FPS. The source isn't in the project, so you can't run them from a checkout. How they were made:
[the 2026-12-03 measurement](../../External/frostjit/Docs/archive/JIT-history.md#the-nine-game-style-kernels-rebuilt-and-re-measured-2026-12-03).
