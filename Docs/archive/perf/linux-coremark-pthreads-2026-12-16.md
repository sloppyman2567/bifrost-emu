# Linux CoreMark with one to eight workers

December 16, 2026 · [Performance overview](../../Development/PERFORMANCE.md#coremark-several-threads) ·
[Historical rc.1 measurements](../../../External/frostjit/Docs/archive/JIT-history.md#coremark-native-and-multithreaded-2026-11-25)

## Results

Total iterations per second, across all workers. Higher is better.

| Workers | Runtime | Run 1 | Run 2 | Run 3 | Median | Scaling vs one worker |
|---:|---|---:|---:|---:|---:|---:|
| 1 | FrostJIT | 23,363.39 | 23,778.95 | 24,262.42 | 23,778.95 | 1.00× |
| 1 | Native | 44,551.37 | 44,519.63 | 44,887.33 | 44,551.37 | 1.00× |
| 2 | FrostJIT | 48,381.63 | 48,737.69 | 49,012.40 | 48,737.69 | 2.05× |
| 2 | Native | 85,484.70 | 89,285.71 | 89,245.87 | 89,245.87 | 2.00× |
| 4 | FrostJIT | 94,975.78 | 98,667.98 | 97,451.64 | 97,451.64 | 4.10× |
| 4 | Native | 177,053.82 | 177,415.06 | 177,257.82 | 177,257.82 | 3.98× |
| 8 | FrostJIT | 173,520.74 | 182,332.03 | 191,828.12 | 182,332.03 | 7.67× |
| 8 | Native | 347,523.89 | 343,524.56 | 347,493.70 | 347,493.70 | 7.80× |

The FrostJIT medians were **53.4%, 54.6%, 55.0%, and 52.5%** of matched
native throughput. The eight-worker FrostJIT runs differed by about 10% from
lowest to highest. Small differences between the rows aren't conclusive.
This is Linux CoreMark, not a game or Android frame-time measurement.

## What ran

- Ryzen 7 5800X3D, Linux x86-64, performance governor. Both engines used the
  same CPU sets: `3`, `3,4`, `3,4,5,6`, and `0–7`. No two CPUs in a set
  were siblings. The desktop remained in use; sibling threads were not isolated.
- [CoreMark 1.0 source at `1f483d5b`](https://github.com/eembc/coremark/tree/1f483d5b8316753a742cbf5590caf5bd0a4e4777),
  POSIX port, heap, Clang 23.1.5, `-O3 -pthread -static -DMULTITHREAD=8
  -DUSE_PTHREAD=1 -DPERFORMANCE_RUN=1`. Both executables used static glibc.
  The native build added `-march=x86-64-v2 -mbmi -mbmi2 -mlzcnt -mno-avx`;
  none of the six native benchmark object files contained YMM or ZMM instructions.
- The same two binaries served all worker counts. Arguments were
  `M<N> 0 0 0 500000`, including one pthread worker for `M1`. Every worker
  completed 500,000 iterations. The timed interval was CoreMark's own elapsed
  time, not emulator process startup.
- Alternating complete rounds: native then FrostJIT with ascending worker
  counts, FrostJIT then native with descending counts, and native then
  FrostJIT with ascending counts. The first round resumed after a connection
  loss, keeping completed samples and rerunning the interrupted sample.
  All 24 reported runs lasted at least ten seconds and returned `e9f5 / e714 /
  1fd7 / 8e3a / bd59` (seed, list, matrix, state, final; per worker where applicable).
- The emulator was the Linux release build from `7591c6d43570b1adc085cedba58aa985e6433d77`,
  GCC 16.2.1, SDL/GL enabled. Its bytes matched the executable in the checkout
  at `d13edb1f1735866bd32aeb689b7d161a4b73af74`. Those commits have identical
  `Source/`, `Include/` and Makefile contents. Default JIT, disk cache off,
  no `BIFROST_*` overrides in timed runs. A separate diagnostic confirmed
  multithreaded JIT code with two workers. No timed QEMU or 16-worker control.

<details>
<summary>SHA-256 fingerprints</summary>

```text
c845f5a13013f3b039f2eac059929f0f5917cc1b0ed38d9ffa23a8305b81de23  bifrost-emu
eb85c811bc7430dc8624f1c7b17ca6a7bd7972bdb76ff8cfc3f0d87c1452095c  ARM64 CoreMark
a936d7fc6b8100109015d04b6e5599efafacefe2b5ab399197e4490468e30305  native pthread CoreMark
```

</details>

## Why the native score is higher than the previous 38,741

After the main series, all four native builds ran on CPU 3 with 500,000
iterations each, first in the order shown, then in reverse. Both trials per
build passed CRC validation. The GCC row is the byte-identical `-O3` executable
from the [December 15 comparison](linux-coremark-2026-12-15.md).

| Native build | Run 1 | Run 2 | Midpoint |
|---|---:|---:|---:|
| Previous GCC 16.2.1, generic x86-64, no pthread worker | 38,202.93 | 37,408.35 | 37,805.64 |
| Clang 23.1.5, generic x86-64, no pthread worker | 44,694.73 | 43,825.05 | 44,259.89 |
| Clang 23.1.5, x86-64-v2 with BMI/LZCNT, no pthread worker | 43,607.19 | 43,155.53 | 43,381.36 |
| Clang 23.1.5, x86-64-v2 with BMI/LZCNT, one pthread worker | 43,166.71 | 42,944.26 | 43,055.48 |

Changing the compiler alone raised the generic native score by 17.1% in
this side test. A different CPU target or a pthread worker wasn't needed
for the higher score. Clang turned the same source CRC loop into a table
lookup on both x86-64 and ARM64. The x86-64 `crcu8` routine went from 62
static instructions to seven. This shows a code-generation difference; it
does not measure how much of the score increase came from CRC alone.
