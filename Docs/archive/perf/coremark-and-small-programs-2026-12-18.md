# CoreMark and small programs, December 18 rerun

December 18, 2026 · [Performance overview](../../Development/PERFORMANCE.md) · [December 15 rerun](linux-coremark-2026-12-15.md)

On the `-O3` CoreMark build FrostJIT ran at 56.96% and 58.79% of native in two sets on a busy desktop. An A/B in one
session put the current build about 4% behind the December 15 build (`eb0f3b9b`). That matches the measured cost of
the single-thread epoch poll (−3.9%), which lets `frost::CPU::stop()`, `alarm` and Ctrl-C end a guest spinning in a JIT
loop ([JIT history](../../../External/frostjit/Docs/archive/JIT-history.md#single-threaded-loops-poll-the-preemption-epoch-2026-12-18)).

## CoreMark `-O3`, native and FrostJIT

Iterations per second, `0 0 0 400000`. Each set ran in the order N F, F N, F N, N F.

| Set | Runtime | Trial 1 | Trial 2 | Trial 3 | Trial 4 | Median | % native |
|---|---|---:|---:|---:|---:|---:|---:|
| 1 | Native x86-64 | 35,223.67 | 34,497.63 | 35,900.20 | 36,176.18 | 35,561.93 | 100% |
| 1 | FrostJIT | 21,105.95 | 19,995.00 | 20,497.05 | 20,016.01 | 20,256.53 | 56.96% |
| 2 | Native x86-64 | 37,040.47 | 35,935.68 | 36,294.35 | 36,023.05 | 36,158.70 | 100% |
| 2 | FrostJIT | 20,873.56 | 21,084.81 | 21,636.83 | 21,430.48 | 21,257.65 | 58.79% |

Native was 6.7% to 8.2% below its December 15 median (38,741), so the desktop load cost both runtimes. Chrome, Brave
and Surfshark were running (load average about 6 during set 1, about 1 at the start of set 2). CPU 11, the sibling of
CPU 3, averaged 2% to 4% busy; that does not measure contention for the shared L3 cache.

## A/B against the December 15 build

The December 15 source (`eb0f3b9b`) was rebuilt from `git archive` in a separate folder with the current compiler. Its
executable (`d36b2c5a`) is not the December 15 file (`d0e186ef`). Order: old new, new old, new old, old new.

| Pair | `eb0f3b9b` | Current | Current vs old |
|---|---:|---:|---:|
| 1 | 22,239.52 | 21,477.66 | −3.4% |
| 2 | 23,554.35 | 22,442.91 | −4.7% |
| 3 | 23,609.96 | 22,985.86 | −2.6% |
| 4 | 23,575.18 | 20,432.14 | −13.3% |
| Median | 23,564.77 | 21,960.28 | −6.8% |

The current build lost all four pairs; the median paired change is −4.1%. The old build ran within 1.5% of its December
15 median, so the session was close to normal. The current build varied more (20,432 to 22,986). Nothing disables the
poll at run time, so it was not confirmed by turning it off; the library split itself measured +0.4% on CoreMark.

## Small programs

Median of three runs after one warm-up, each the program's own figure (`bench_mips` from wall time). Compared with
November 29 (rc.2): the JIT columns are within 0% to 7% (fib and qsort equal or faster; matrix −4.6%; bench_mips −7.2%;
memcpy −4%, its runs spanning 11,640 to 12,860 MiB/s). The interpreter is 3% to 15% slower; the library split was
measured at +6.7% on `bench_fib --no-jit` and is not fixed.

| Benchmark | Interpreter runs | JIT runs |
|---|---|---|
| fib(35) | 7.63, 7.50, 7.51 s | 0.054, 0.053, 0.054 s |
| memcpy 256 MiB | 179, 183, 185 MiB/s | 12,240, 11,640, 12,860 MiB/s |
| qsort 100K ints | 4.681, 4.710, 4.675 s | 0.061, 0.060, 0.062 s |
| matrix 256×256 | 11.7, 11.7, 11.2 MFLOPS | 1,221, 1,233, 1,227 MFLOPS |
| bench_mips | 44.96, 45.17, 45.44 MIPS | 4,265, 4,219, 4,094 MIPS |

## What ran

- Guest CoreMark: `Tests/Unit/coremark.elf` (`38607815`, the December 15 `-O3` build); every run exceeded ten seconds
  and validated all five CRCs (`e9f5 / e714 / 1fd7 / 8e3a / 65c5`). Native: the December 15 `-O3` executable
  (`6b6750e2`).
- FrostJIT: `79a49095` plus the uncommitted move of the core into `External/frostjit/` (comments and two message
  strings changed in core code), release SDL/GL build (`d942b22d`), `--no-jit-disk-cache`, no `BIFROST_` overrides.
- Ryzen 7 5800X3D, performance governor, each trial a fresh process pinned to CPU 3.
- Six `-O2` trials of an interrupted run (native, FrostJIT and QEMU 11.1.3) all validated; they are not used above.
