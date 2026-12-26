# Bifrost 2.4.0 and Waydroid on Android binaries

December 25, 2026 · [Performance overview](../../Development/PERFORMANCE.md) · [December 15 report](android-frostjit-waydroid-2026-12-15.md)

The same ARM64 Android programs on Bifrost 2.4.0 and on Waydroid's `libndk_translation` 0.2.3. Bifrost ran with its default
settings and again with JIT regions on. An x86-64 build of the same source ran natively inside Waydroid. Don't use these numbers to
predict a game's frame rate.

## CoreMark

Iterations per second, higher is better. Medians of three rounds with one thread and two rounds with four.

| Threads | Native x86-64 | Waydroid libndk | Bifrost | Bifrost, regions on |
|---|---:|---:|---:|---:|
| 1 | 33,329 | 19,058 (57%) | 22,655 (68%) | 23,587 (71%) |
| 4 | 129,069 | 75,718 (59%) | 84,253 (65%) | 86,886 (67%) |

With one thread Bifrost is 19% ahead of Waydroid, and 24% with regions. With four threads it's 11% and 15%. Its slowest run was
faster than Waydroid's fastest in every case. Waydroid scored as on December 15 (19,015), when Bifrost had 19,622.

## Small programs

Milliseconds, lower is better. Medians of five rounds; within a round each part counts its best of nine passes (the first-run rows
count the run they name, the Box2D row the mean of 300 steps). The last two columns say how many times as fast as Waydroid.

| Part | Native | Waydroid | Bifrost | Regions on | Bifrost vs Waydroid | Regions vs Waydroid |
|---|---:|---:|---:|---:|---:|---:|
| Small function calls | 0.679 | 2.956 | 2.320 | 1.450 | 1.27× | 2.04× |
| Virtual calls | 1.361 | 3.741 | 3.821 | 3.054 | 0.98× | 1.22× |
| Walking a tree of buttons | 1.496 | 4.906 | 4.217 | 3.435 | 1.16× | 1.43× |
| Dictionary lookups | 0.797 | 3.114 | 2.723 | 1.642 | 1.14× | 1.90× |
| Walking a list | 0.756 | 2.259 | 2.091 | 1.711 | 1.08× | 1.32× |
| Building text | 0.533 | 1.634 | 1.665 | 1.581 | 0.98× | 1.03× |
| Sorting | 2.088 | 4.859 | 3.571 | 3.228 | 1.36× | 1.51× |
| 4×4 matrices | 2.183 | 3.027 | 3.170 | 3.095 | 0.95× | 0.98× |
| Taking a free lock | 1.182 | 10.48 | 1.822 | 1.747 | 5.75× | 6.00× |
| Atomic adds | 1.032 | 8.380 | 1.963 | 1.220 | 4.27× | 6.87× |
| Allocating and freeing memory | 3.037 | 5.715 | 14.10 | 11.47 | 0.41× | 0.50× |
| Marking objects (garbage collection) | 0.319 | 0.505 | 0.722 | 0.727 | 0.70× | 0.69× |
| 3,000 new functions, first run | 0.047 | 8.857 | 27.75 | 28.27 | 0.32× | 0.31× |
| 3,000 new functions, fourth run | 0.034 | 0.707 | 0.956 | 0.973 | 0.74× | 0.73× |
| Box2D pile, one step | 3.828 | 10.72 | 8.481 | 8.650 | 1.26× | 1.24× |
| Game menu imitation, first opening | 0.398 | 10.01 | 16.60 | 16.82 | 0.60× | 0.60× |
| Game menu imitation, warm | 0.265 | 1.432 | 1.072 | 0.942 | 1.34× | 1.52× |
| SHA-256 | 7.700 | 14.00 | 10.70 | 10.69 | 1.31× | 1.31× |
| Compressing | 1.888 | 3.159 | 2.711 | 2.619 | 1.17× | 1.21× |
| Decompressing | 1.369 | 2.274 | 2.286 | 2.307 | 0.99× | 0.99× |
| Reading words from text | 1.268 | 3.464 | 1.899 | 1.900 | 1.82× | 1.82× |
| Dependent FP64 multiply-adds | 0.422 | 0.690 | 0.696 | 0.696 | 0.99× | 0.99× |
| Eight independent FP32 multiply-adds | 0.361 | 0.721 | 0.994 | 0.995 | 0.73× | 0.72× |
| Vector multiply, then add | 0.541 | 0.541 | 1.085 | 1.097 | 0.50× | 0.49× |
| 64×64 FP32 product | 0.168 | 0.909 | 1.327 | 1.333 | 0.69× | 0.68× |
| 128×128 FP32 product | 0.289 | 1.195 | 1.690 | 1.691 | 0.71× | 0.71× |
| Sines, cosines and square roots | 0.881 | 2.159 | 2.055 | 1.826 | 1.05× | 1.18× |

- Waydroid runs its own native memory allocator, from another Android version, so the allocation row compares more than the JITs.
- Bifrost spends longer on code it sees for the first time. Its JIT disk cache was off here.
- Vector and matrix arithmetic is Bifrost's weakest spot against Waydroid.
- Regions help code made of many small calls and change nothing in plain loops. The Box2D step was 2% slower with them.

## Conditions

- Ryzen 7 5800X3D, performance governor, one core for each single-threaded run (CPU 3) and CPUs 2 to 5 for four threads. A desktop and
  an idle Waydroid ran beside the tests, with a load average of 1.1 to 1.9 before the four-thread runs.
- The order of the four setups changed each round. All runs of a program gave the same checksum or the same five CoreMark CRCs.
- CoreMark 1.0 at `-O3`, arguments `0 0 0 250000` (200000 with four threads). Some runs took less than ten seconds, which CoreMark notes
  as an error of its own; their CRCs are right.
- Android NDK r30, `android26`. The x86-64 rows for multiply-adds and matrices come from a build with `-mfma`, run three times
  afterwards; without it they call a slow software version.
- Bifrost: `--android-runtime`, disk cache off, build of `47c6e0dc`
  (SHA-256 `dc720645c319c39bfe258cea1cb4ff6e618cfe19a5d9c2409e3f2297e6ca11a2`). Waydroid: Android 13, its ARM64 program runner.
- The two use different loaders and Bionic libraries. This tests programs, not apps or games.

## Second race, with quick start (the same evening)

The same programs on the build of `1e8d83ca`, with two more setups: JIT quick start alone, and quick start with regions. Quick start gives code it
sees for the first time a simple translation, and improves it once it runs often. The method is the one above. All runs of a program gave the same results.

CoreMark, iterations per second, higher is better:

| Threads | Native x86-64 | Waydroid libndk | Bifrost | Regions | Quick start | Both |
|---|---:|---:|---:|---:|---:|---:|
| 1 | 33,638 | 19,327 (57%) | 22,934 (68%) | 24,385 (72%) | 24,141 (72%) | 24,274 (72%) |
| 4 | 131,600 | 77,285 (59%) | 87,423 (66%) | 85,293 (65%) | 86,110 (65%) | 87,203 (66%) |

Quick start alone was 5% ahead of the default with one thread. It isn't meant to speed up code that runs for long, and the lead is gone with four threads.
Its cause was not looked at; where the code lands in memory can move CoreMark by a few percent.
The four-thread row has two rounds, and its four Bifrost setups are too close to rank.

Small programs, milliseconds, lower is better:

| Part | Waydroid | Bifrost | Regions | Quick start | Both | Bifrost vs Waydroid | Both vs Waydroid |
|---|---:|---:|---:|---:|---:|---:|---:|
| Small function calls | 2.839 | 2.315 | 1.438 | 2.334 | 1.452 | 1.23× | 1.96× |
| Virtual calls | 3.670 | 3.670 | 3.091 | 3.661 | 3.124 | 1.00× | 1.17× |
| Walking a tree of buttons | 4.882 | 4.147 | 3.557 | 4.274 | 3.545 | 1.18× | 1.38× |
| Dictionary lookups | 3.144 | 2.703 | 1.656 | 2.707 | 1.652 | 1.16× | 1.90× |
| Walking a list | 2.246 | 2.102 | 1.727 | 2.075 | 1.672 | 1.07× | 1.34× |
| Building text | 1.640 | 1.643 | 1.569 | 1.635 | 1.577 | 1.00× | 1.04× |
| Sorting | 4.906 | 3.521 | 3.266 | 3.537 | 3.226 | 1.39× | 1.52× |
| 4×4 matrices | 3.030 | 3.146 | 3.095 | 3.130 | 3.089 | 0.96× | 0.98× |
| Taking a free lock | 10.46 | 1.807 | 1.781 | 1.762 | 1.746 | 5.79× | 5.99× |
| Atomic adds | 8.362 | 1.830 | 1.353 | 1.962 | 1.219 | 4.57× | 6.86× |
| Allocating and freeing memory | 5.582 | 13.89 | 11.51 | 14.05 | 11.49 | 0.40× | 0.49× |
| Marking objects (garbage collection) | 0.499 | 0.722 | 0.723 | 0.720 | 0.721 | 0.69× | 0.69× |
| 3,000 new functions, first run | 8.880 | 28.1 | 27.8 | 10.34 | 10.54 | 0.32× | 0.84× |
| 3,000 new functions, fourth run | 0.682 | 0.967 | 0.971 | 0.547 | 0.535 | 0.71× | 1.27× |
| Box2D pile, one step | 10.79 | 8.457 | 8.858 | 8.358 | 8.492 | 1.28× | 1.27× |
| Game menu imitation, first opening | 10.24 | 16.57 | 16.79 | 7.919 | 7.947 | 0.62× | 1.29× |
| Game menu imitation, warm | 1.458 | 1.099 | 0.955 | 1.087 | 0.959 | 1.33× | 1.52× |
| SHA-256 | 13.96 | 10.7 | 10.71 | 10.7 | 10.7 | 1.30× | 1.30× |
| Compressing | 3.156 | 2.748 | 2.663 | 2.768 | 2.679 | 1.15× | 1.18× |
| Decompressing | 2.266 | 2.278 | 2.295 | 2.322 | 2.292 | 0.99× | 0.99× |
| Reading words from text | 3.464 | 1.899 | 1.900 | 1.899 | 1.900 | 1.82× | 1.82× |
| Dependent FP64 multiply-adds | 0.690 | 0.696 | 0.696 | 0.696 | 0.696 | 0.99× | 0.99× |
| Eight independent FP32 multiply-adds | 0.631 | 0.994 | 0.995 | 0.994 | 0.995 | 0.63× | 0.63× |
| Vector multiply, then add | 0.541 | 1.085 | 1.085 | 1.085 | 1.085 | 0.50× | 0.50× |
| 64×64 FP32 product | 0.912 | 1.332 | 1.331 | 1.315 | 1.340 | 0.68× | 0.68× |
| 128×128 FP32 product | 1.203 | 1.679 | 1.634 | 1.629 | 1.646 | 0.72× | 0.73× |
| Sines, cosines and square roots | 2.146 | 2.048 | 1.819 | 2.064 | 1.844 | 1.05× | 1.16× |

- With both options Bifrost is faster in 17 of the 27 rows, level in one (decompressing) and slower in nine. In the 17, its slowest round was faster than
  Waydroid's fastest.
- Over all 27 rows (geometric mean) Bifrost runs at 1.02× Waydroid's speed by default and at 1.22× with both. Locks and atomic adds pull that up: without those two
  rows it's 0.90× and 1.07×.
- New code was three times slower than on Waydroid. With quick start the first run is 1.2 times slower, and from the fourth run on it's faster.
- Allocating memory, marking objects, and most vector and matrix arithmetic are as before: Waydroid leads by 1.4 to 2 times. Two of the nine slower rows,
  4×4 matrices and dependent FP64 multiply-adds, are within 2%.

SHA-256 of the build: `ab39bc406d419b0715751496639e34375ba802dbc6f838610e71476eac4b879f`. The load average was 1.0 to 1.8 before the four-thread runs.
