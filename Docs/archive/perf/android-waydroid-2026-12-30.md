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

Native and Waydroid were 3 to 4% below their December 25 medians. Then, Bifrost had 22,934 with quick start off, and 24,141 with it on, as it is by default now.

### Regions, and the build of December 25

The 24,385 with regions on December 25 was with quick start off. With it on, regions added nothing then either (24,274 against 24,141). Seven more rounds
the same evening, the saved 2.4.0 build and 2.7.0 taking turns, quick start on, 150,000 iterations:

| Build | Regions off | Regions on | Gain from regions, median of the pairs |
|---|---:|---:|---:|
| 2.4.0 | 23,249 (20,227–24,280) | 23,073 (22,268–24,155) | −2.2% |
| 2.7.0 | 22,315 (19,453–22,838) | 21,923 (21,383–22,652) | −2.0% |

2.7.0 was slower in 12 of the 14 pairs, by 4 to 5% going by the medians. It isn't doing more work: `perf stat` counted 674,483 instructions an iteration
against 669,968 (+0.7%) with quick start, and 671,566 against 671,958 without. In those eight runs neither build was ahead every time, and one build swung
from 21,066 to 24,237. With quick start on, 2.7.0 had about twice the branch misses (367 and 470 an iteration, against 208 and 171). The cause is
[below](#where-the-branch-misses-came-from). Two video encoders were running on other cores when the rounds began.

Then the same with quick start off, 100,000 iterations, seven rounds, no encoders:

| Build | Regions off | Regions on | Gain from regions, median of the pairs | Branch misses an iteration, off / on |
|---|---:|---:|---:|---:|
| 2.4.0 | 23,283 (21,901–23,657) | 23,084 (22,095–23,657) | +0.2% | 184 / 180 |
| 2.7.0 | 22,748 (19,619–23,958) | 22,821 (22,336–23,524) | +2.4% | 184 / 174 |

So the 6% that regions gained on December 25, in three rounds, didn't come back in either build. They save 1.6% of the instructions, and single pairs differ by
up to 14%. 2.7.0 against 2.4.0 is −2.3% without regions and −0.2% with them, within that noise, and the branch misses are equal. The larger gap and the extra
misses above came only with quick start on.

### Where the branch misses came from

Nearly all extra misses are indirect jumps: from 26 to 328 an iteration in runs of the same 2.7.0 build, which seems to depend on where its code lands in
memory. One run each with `BIFROST_NO_ASLR=1` gave 186 for 2.7.0 and
33 for 2.4.0. Instruction sampling (`ibs_op`) puts 184 of 339 sampled misses on
one jump, the return of `core_state_transition`, split between its two callers (`0x37ec` and `0x385c`); 2.4.0 has no such spot. The hot blocks around it
end up as Carry code that links directly in both builds, and the block it leads to is the same byte for byte.

A program with one thread returns through a jump to a looked-up address, which the CPU has to predict from the jumps before it. The likely reason is that
the two callers' loops look alike to the predictor at some addresses; that is inferred, not shown. A program with several threads uses real calls and returns
instead, and has none of this: with four threads both builds miss 1 to 2 indirect jumps an iteration and under 1 return of 1,350. Android apps and games
always have several threads.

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
