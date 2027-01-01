# Bifrost 2.8.1 and Waydroid on Android binaries, and CoreMark on Linux

January 1, 2027 · [Performance overview](../../Development/PERFORMANCE.md) · [December 30 report](android-waydroid-2026-12-30.md) · [December 25 report](android-waydroid-2026-12-25.md)

The programs of the earlier races on Bifrost 2.8.1 (FrostJIT 1.5.6) and Waydroid's `libndk_translation`. Don't use these numbers to predict a game's frame rate.

## Android CoreMark, one thread

Iterations per second, higher is better, four rounds, arguments `0 0 0 250000`.

| | Runs | Median | Share of native |
|---|---|---:|---:|
| Native x86-64 | 33,196 / 33,607 / 33,503 / 33,535 | 33,519 | 100% |
| Waydroid | 19,341 / 19,113 / 19,137 / 19,386 | 19,239 | 57% |
| Bifrost | 22,083 / 21,868 / 21,922 / 23,014 | 22,002 | 66% |
| Bifrost, regions on | 22,134 / 22,944 / 22,468 / 22,278 | 22,373 | 67% |

Bifrost is 14% ahead of Waydroid, after 18% with 2.7.0 on December 30. Bifrost's median moved by +0.6%, Waydroid's by +3.9% and native's by +2.7%, so that is
the difference between two days. The runs with and without regions overlap.

## Linux CoreMark, one thread

Iterations per second, four rounds.

| Build | Native x86-64 (range) | Bifrost (range) | Share of native |
|---|---:|---:|---:|
| `-O2` (`coremark-o2.elf`) | 38,666 (38,584–38,690) | 22,692 (22,605–22,699) | 58.7% |
| `-O3` (`coremark.elf`) | 38,680 (38,627–39,117) | 23,561 (22,985–23,983) | 60.9% |
| GCC 16.2 `-O2`, the pair of the FrostJIT runner test | 38,436 (38,197–38,691) | 22,738 (22,502–22,887) | 59.2% |

QEMU 11.2.0 ran the third guest build at 9,586 (7,850–9,591), 24.9% of native. The native `-O2` and `-O3` programs were built from CoreMark's source with GCC 16.2.1
and the flags of [December 15](linux-coremark-2026-12-15.md). The guest files are the same as then.

## The 27 small programs

Milliseconds, medians of seven rounds, lower is better. The last column says whether every Bifrost run (regions off) was faster or slower than every Waydroid run.

| Part | Native | Waydroid | Bifrost | Regions on | Bifrost vs Waydroid | Every run |
|---|---:|---:|---:|---:|---:|---|
| Small function calls | 0.677 | 2.860 | 2.317 | 1.396 | 1.23× | faster |
| Calls through pointers | 1.404 | 3.636 | 3.747 | 3.168 | 0.97× | mixed |
| Walking a tree of buttons | 1.494 | 4.812 | 4.069 | 3.462 | 1.18× | faster |
| Dictionary lookups | 0.797 | 3.124 | 2.720 | 1.869 | 1.15× | faster |
| Lists | 0.755 | 2.256 | 2.217 | 1.653 | 1.02× | mixed |
| Text | 0.534 | 1.615 | 1.322 | 1.257 | 1.22× | faster |
| Sorting | 2.085 | 4.929 | 3.528 | 2.954 | 1.40× | faster |
| 4×4 matrices | 2.175 | 3.046 | 3.111 | 3.042 | 0.98× | mixed |
| Taking a free lock | 1.175 | 10.48 | 1.803 | 1.716 | 5.81× | faster |
| Atomic adds | 1.033 | 8.401 | 1.964 | 1.219 | 4.28× | faster |
| Allocating and freeing memory | 3.006 | 5.585 | 15.22 | 11.62 | 0.37× | slower |
| Marking objects | 0.326 | 0.504 | 0.716 | 0.716 | 0.70× | slower |
| 3,000 new functions, first run | 0.047 | 8.817 | 8.975 | 9.033 | 0.98× | mixed |
| 3,000 new functions, fourth run | 0.034 | 0.684 | 0.574 | 0.509 | 1.19× | faster |
| SHA-256 | 7.690 | 14.02 | 10.48 | 9.757 | 1.34× | faster |
| Compressing | 1.889 | 3.188 | 2.740 | 2.657 | 1.16× | mixed |
| Decompressing | 1.370 | 2.243 | 1.872 | 1.873 | 1.20× | faster |
| Reading words | 1.263 | 3.567 | 1.897 | 1.663 | 1.88× | faster |
| Dependent FP64 multiply-adds | 27.55 | 0.690 | 0.696 | 0.696 | 0.99× | slower |
| Eight independent FP32 multiply-adds | 7.671 | 0.634 | 0.995 | 0.994 | 0.64× | slower |
| Vector multiply, then add | 0.541 | 0.541 | 0.902 | 0.905 | 0.60× | slower |
| 64×64 FP32 product | 0.472 | 0.917 | 1.181 | 1.151 | 0.78× | slower |
| 128×128 FP32 product | 0.451 | 1.203 | 1.317 | 1.286 | 0.91× | slower |
| Sine and cosine | 0.877 | 2.130 | 2.021 | 1.820 | 1.05× | mixed |
| Game menu imitation, first opening | 0.395 | 10.11 | 7.471 | 7.844 | 1.35× | faster |
| Game menu imitation, warm | 0.263 | 1.463 | 1.056 | 0.884 | 1.39× | faster |
| Box2D pile, one step | 3.834 | 10.84 | 8.433 | 8.396 | 1.29× | faster |

Bifrost is faster in 17 of 27, 1.16× as a geometric mean; with regions in 19, 1.30×. Quick start was still an option on
December 25 and is on by default now. Waydroid runs a native memory allocator of its own, so that row compares more than the two translators.

## The made-up game

`Tests/Apps/bench_game.c`, 3,000 frames, microseconds a frame, medians of five rounds, lower is better.

| Part | Native | Waydroid | Bifrost | Regions on | Bifrost vs Waydroid |
|---|---:|---:|---:|---:|---:|
| Objects | 34.2 | 85.4 | 75.1 | 74.9 | 1.14× |
| Collisions | 141.6 | 362.8 | 332.3 | 330.4 | 1.09× |
| Animation | 31.6 | 76.6 | 73.8 | 73.1 | 1.04× |
| Script | 54.4 | 145.6 | 102.9 | 100.5 | 1.41× |
| Draw list | 64.8 | 135.4 | 120.0 | 116.3 | 1.13× |
| Sound and pixels | 16.8 | 309.7 | 32.3 | 32.4 | 9.59× |
| Whole frame | 343.3 | 1,114.6 | 738.1 | 725.6 | 1.51× |
| First frame | 355.0 | 3,987.6 | 2,127.7 | 2,116.4 | 1.87× |

Whole frame, all runs: native 342.2–346.0, Waydroid 1,112.6–1,126.0, Bifrost 730.3–744.8, regions 721.5–745.2.

## Matrices and the mixed loop

Milliseconds per batch, medians of eight pairs (range), lower is better. No native run.

| Program | Waydroid | Bifrost |
|---|---:|---:|
| Mixed C | 308.1 (305.0–318.9) | 103.8 (102.6–104.8) |
| 4,096 64×64 FP32 products | 224.9 (222.5–396.6) | 179.6 (177.0–182.3) |
| 512 128×128 FP32 products | 155.2 (154.1–158.4) | 145.2 (141.9–146.4) |

## Conditions

- Ryzen 7 5800X3D, performance governor, one program at a time on CPU 3, nobody at the desktop, load average 0.7 to 2.1. The other thread of that core was over 15%
  busy in 2 of the 112 small runs and in none of the other Android ones. It was not watched on Linux.
- The engines changed order each round. Every program gave the same checksum, CoreMark CRCs or bytes on all of them.
- Bifrost: default settings, disk cache off, SHA-256 `6089a3018683ac535a65360d446b22c69225ae4a0a732a8717c23aea5e51b97f`. Waydroid: Android 13, its ARM64 program runner, its window open and its screen kept
  on, because it freezes otherwise.
- The two use different loaders and Bionic libraries. This tests programs, not apps or games.
