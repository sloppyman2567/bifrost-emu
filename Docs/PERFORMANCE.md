# Performance

How fast the JIT is on one PC. These numbers are for comparing builds on the same machine. They don't tell you how fast a game will run.

## CoreMark, one thread

CoreMark (December 9, 2026), measured on a Ryzen 7 5800X3D with the CPU governor on `performance`. Each number is the median of three runs of at least ten
seconds, pinned to one core. The development build was measured by itself on December 9. It is rc.3 plus 60 commits, among them twelve host registers
and six-register loop pins. The rc.3, native and QEMU rows were measured on December 3; the rc.2 and rc.1 rows were measured on November 29, taking turns,
while the desktop was in use, and the beta.3 row is from November 25. How it was measured: [rc.3](archive/JIT-history.md#rc3-measurements-2026-12-03),
[rc.2](archive/JIT-history.md#rc2-measurements-2026-11-29), [the rest](archive/JIT-history.md#coremark-native-and-multithreaded-2026-11-25).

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

A [separate check on December 14](archive/perf/coremark-2026-12-14.md) ran one AArch64 binary under three JITs.
FrostJIT reached 22,330 iterations/s, Dynarmic 9,848 and ARMeilleure 5,433. The last two used custom Linux harnesses.
Compare those results with each other, not with the older table above.

The [floating-point, matrix and mixed tests](archive/perf/fp-mixed-2026-12-14.md) compare the three JITs with native x86-64.
They show where handwritten loops and the same C code compiled for each CPU give different results.

## CoreMark, several threads

Iterations per second for all threads together. These are rc.1's figures from November 25; rc.3 and rc.2 haven't been measured with several threads yet.

| Threads | Native | bifrost-emu | QEMU | bifrost-emu / native |
|---|---|---|---|---|
| 1 | 38,647 | 19,133 | 7,648 | 50% |
| 2 | 76,967 | 34,916 | 16,071 | 45% |
| 4 | 151,774 | 68,021 | 31,713 | 45% |
| 8 | 297,122 | 130,007 | 61,101 | 44% |
| 16 | 404,756 | 136,246 | 67,004 | 34% |

This CPU has eight cores with two threads each. Going from eight threads to sixteen helps native code but hardly helps Bifrost or QEMU. Beta.3 reached
102,191 with eight threads, so rc.1 is 27% faster there.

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
and uses 10% fewer CPU cycles. Game loading times haven't been measured yet.

## Small programs

Each benchmark with the interpreter and with the JIT in rc.2, pinned to one core (median of three runs, November 29). The JIT times include translating.

| Benchmark | Interpreter | JIT | Speedup |
|---|---|---|---|
| fib(35) | 6.74 s | 0.056 s | ~120x |
| memcpy 256 MiB | 202 MiB/s | ~12,750 MiB/s | ~63x |
| qsort 100K ints | 4.25 s | 0.063 s | ~67x |
| matrix 256×256 | 12.0 MFLOPS | ~1,286 MFLOPS | ~107x |
| bench_mips (800M instructions) | ~53 MIPS | ~4,545 MIPS | ~86x |

You can run them yourself with `Scripts/Bench/run_benchmarks.py`. The JIT needs SSE4.1 and FMA3, and uses AVX2, SSE4.2, F16C, LZCNT, BMI2 and PCLMULQDQ when the CPU
has them. It doesn't use AVX-512. Notes on single games are on their pages, for example [Doom 3](Apps/doom3.md).

## Game-style kernels

Nine kernels rebuilt from engine shapes (hash, a VM loop, an audio mixer, collision, particles, culling, animation blending,
skinning and 4x4 matrix multiplication) take about 3.9 times as long as an x86-64 build of the same source, as a geometric
mean. The worst is culling at about 13 times. They are a reconstruction that isn't in the tree, so they can't be re-run from a
checkout. Details: [the 2026-12-04 checkpoint](archive/JIT-history.md#common-neon-forms-out-of-the-interpreter-2026-12-04).
