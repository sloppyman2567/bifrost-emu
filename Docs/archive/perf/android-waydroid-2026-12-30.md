# Bifrost 2.7.0 and Waydroid on Android binaries

December 30, 2026 · [Performance overview](../../Development/PERFORMANCE.md) · [December 25 report](android-waydroid-2026-12-25.md)

The programs of three earlier races again, on Bifrost 2.7.0 (FrostJIT 1.5.5) and on Waydroid's `libndk_translation`. Don't use these numbers to predict a
game's frame rate.

## CoreMark, one thread

Iterations per second, higher is better, three rounds. The program of December 25, arguments `0 0 0 250000`.

| | Runs | Median | Share of native |
|---|---|---:|---:|
| Native x86-64 | 32,358 / 32,882 / 32,633 | 32,633 | 100% |
| Waydroid | 18,386 / 18,743 / 18,521 | 18,521 | 57% |
| Bifrost | 20,525 / 21,865 / 22,298 | 21,865 | 67% |
| Bifrost, regions on | 21,686 / 21,185 / 21,038 | 21,185 | 65% |

All four, native included, were 2 to 5% below the December 25 medians, and more with regions on (24,385 then). Why was not looked at.

## The made-up game

`Tests/Apps/bench_game.c`, 3,000 frames, microseconds a frame, medians of five rounds, lower is better.

| Part | Native | Waydroid | Bifrost | Regions on | Bifrost vs Waydroid |
|---|---:|---:|---:|---:|---:|
| Objects | 35.1 | 88.1 | 76.5 | 77.2 | 1.15× |
| Collisions | 145.6 | 376.3 | 343.4 | 346.1 | 1.10× |
| Animation | 32.3 | 78.5 | 75.7 | 74.9 | 1.04× |
| Script | 56.7 | 149.2 | 100.1 | 103.5 | 1.49× |
| Draw list | 66.8 | 139.4 | 125.1 | 125.5 | 1.11× |
| Sound and pixels | 17.5 | 318.7 | 32.8 | 33.7 | 9.71× |
| Whole frame | 353.5 | 1,150.7 | 753.4 | 759.0 | 1.53× |
| First frame | 327.7 | 4,023.3 | 2,374.1 | 2,238.0 | 1.69× |

Whole frame, all runs: native 350.8 to 359.3, Waydroid 1,136.1 to 1,154.2, Bifrost 744.7 to 764.5, regions 743.0 to 786.1.

## Matrices and the mixed loop

Elapsed milliseconds per batch, medians of eight pairs (range), lower is better. The programs of [December 15](android-frostjit-waydroid-2026-12-15.md),
checked by SHA-256. There was no native run this time.

| Program | Waydroid | Bifrost | Bifrost on December 15 |
|---|---:|---:|---:|
| Mixed C | 315.6 (310.9–330.8) | 105.1 (103.0–117.0) | 144.3 |
| 4,096 64×64 FP32 products | 230.4 (226.5–377.8) | 182.5 (179.0–191.3) | 239.4 |
| 512 128×128 FP32 products | 160.1 (157.4–169.4) | 148.3 (145.1–152.1) | 219.8 |

Bifrost won all eight pairs in each row. Which of the changes since December 15 made the difference was not tested.

## Conditions

- Ryzen 7 5800X3D, performance governor, one program at a time on CPU 3. The desktop was in use, with a load average of 6.0 at the start (left from a build)
  and 2.6 at the end. The other thread of that core was over 15% busy in one of the 64 runs (17%, a mixed run on Bifrost).
- The order of the engines changed each round. Every run of a program gave the same checksum, the same five CoreMark CRCs, or for the matrices and the mixed
  loop the same bytes on both translators. The QEMU references of December 14 are gone, so those outputs were not compared with QEMU this time.
- Bifrost: `--android-runtime`, default settings, disk cache off, SHA-256 `418644321680e9c3c72e234fe671320215b8c8c258761b151770d388f93b0a15`. Waydroid:
  Android 13, its ARM64 program runner.
- The two use different loaders and Bionic libraries. This tests programs, not apps or games.
