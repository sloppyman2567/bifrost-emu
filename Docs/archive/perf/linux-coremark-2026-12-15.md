# Linux CoreMark, FrostJIT and native, rerun

December 15, 2026 · [Performance overview](../../Development/PERFORMANCE.md) · [December 14 report](fresh-2026-12-14.md#linux-coremark-with-matched--o2-flags)

FrostJIT ran at 58.59% of native on the `-O2` CoreMark build and at 61.77% on
the `-O3` build. On December 14 the `-O2` build was at 58.73%. Dynarmic and
ARMeilleure were not rerun.

## `-O2` build

Iterations per second, higher is better. Trials ran in the order N F, F N, F N, N F.

| Runtime | Trial 1 | Trial 2 | Trial 3 | Trial 4 | Median | % native |
|---|---:|---:|---:|---:|---:|---:|
| Native x86-64 | 38,306.84 | 38,502.26 | 38,299.50 | 38,369.30 | 38,338.07 | 100% |
| FrostJIT | 21,959.92 | 22,478.22 | 22,447.95 | 22,483.28 | 22,463.09 | 58.59% |

## `-O3` build

Same order.

| Runtime | Trial 1 | Trial 2 | Trial 3 | Trial 4 | Median | % native |
|---|---:|---:|---:|---:|---:|---:|
| Native x86-64 | 38,602.59 | 38,880.25 | 38,899.15 | 38,543.07 | 38,741.42 | 100% |
| FrostJIT | 23,916.29 | 23,946.36 | 24,084.78 | 23,419.20 | 23,931.33 | 61.77% |

## What ran

- Guest builds: `Tests/Unit/coremark-o2.elf` (GCC 16.2.0, `-O2 -static -DPERFORMANCE_RUN=1`)
  and `Tests/Unit/coremark.elf` (GCC 15.2.0, `-O2 -static -O3 -DPERFORMANCE_RUN=1  -lrt`,
  so `-O3`). Static AArch64 CoreMark 1.0, 2K performance run, heap.
- Native builds: static x86-64, CoreMark 1.0 (`1f483d5b`), GCC 16.2.1, no `-march`.
  The `-O2` build is the one used on December 14. The `-O3` build came from
  `make PORT_DIR=posix CC=gcc XCFLAGS="-static -O3 -DPERFORMANCE_RUN=1" coremark.exe`
  and prints the same flag string as `coremark.elf`.
- Arguments `0 0 0 400000`. All sixteen runs exceeded ten seconds and validated
  all five CRCs (`e9f5 / e714 / 1fd7 / 8e3a / 65c5`).
- Ryzen 7 5800X3D, performance governor. Each trial was a fresh process pinned to
  CPU 3 (confirmed). CPU 11, its sibling, averaged 1.91% busy in the `-O2` run and
  1.33% in the `-O3` run.
- FrostJIT: revision `eb0f3b9b`, release SDL/GL build, disk cache off, no `BIFROST_`
  overrides.
- Elapsed time from one session. These are integer CoreMark scores, not game frame times.
  The compilers and ISAs differ between the guest and native builds.

<details>
<summary>SHA-256 fingerprints</summary>

```text
74100be02b7f7b0950119344b966f09f081eb0cddae6c004653615faf9f52fb3  coremark-o2.elf
38607815ea1aecefafc65529740c908e0385c4da848d71728e44fec02de52638  coremark.elf
d61d3470191ba28a736537e7773819611f69762cd20719a94193f32273f93491  native -O2
6b6750e2c58663a67df92f6fedd5304e72abc0ed855c47c14694d4e056e4ce91  native -O3
d0e186efccc6957a1df6f809925fda516ccbb203801b882248325f56c897ac6b  Bifrost executable
```

</details>
