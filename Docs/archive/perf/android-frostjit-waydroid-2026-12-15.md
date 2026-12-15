# FrostJIT and Waydroid on Android binaries, rerun

December 15, 2026 · [Performance overview](../../Development/PERFORMANCE.md) · [December 14 report](waydroid-2026-12-14.md)

On Android CoreMark, FrostJIT scored 3.19% above Waydroid's `libndk_translation`
(ratio of medians) and was ahead in all four rounds. On December 14 it was 8.1%
behind. FrostJIT also took 43–54% less time than libndk on the Doom loop, the
4×4 tile and the mixed loop. libndk was still faster on independent FP32 fused
multiply-adds and on 128×128 products.

This reran the [December 14 harness](waydroid-2026-12-14.md) on the same
executables with the same arguments, in the same orders, with the same output
checks. Only the Bifrost build changed (68 commits later). The native Android
x86-64 control ran again. Don't use these numbers to predict game frame times.

## CoreMark

Iterations per second, one fresh process per cell, **higher is better**. Each
round ran all three once, in the order shown.

| Runtime | 1 (NWF) | 2 (FWN) | 3 (WFN) | 4 (NFW) | Median | % of native |
|---|---:|---:|---:|---:|---:|---:|
| Native x86-64 in Waydroid | 33,640.91 | 33,689.48 | 33,712.19 | 33,796.83 | 33,700.84 | 100% |
| Waydroid libndk | 18,987.69 | 18,257.69 | 19,042.44 | 19,252.98 | 19,015.06 | 56.42% |
| FrostJIT | 19,655.19 | 19,589.19 | 19,471.49 | 19,738.33 | 19,622.19 | 58.22% |

FrostJIT was 3.19% above libndk by ratio of medians and 3.02% by the median of
the four paired rounds (+3.52%, +7.29%, +2.25%, +2.52%). Its slowest run is
above libndk's fastest. Percentages divide medians. The median of the
within-round percentages gives 58.27% for FrostJIT and 56.46% for libndk.

Compared with December 14: FrostJIT +15.19% (17,034), libndk +2.56% (18,540)
and native +2.36% (32,925). libndk's share of native held (56.42% against
56.31%). A separate FrostJIT-only run of the same build earlier that day gave
19,473.50.

Each run used CoreMark 1.0 (`1f483d5b`), 2K performance run, heap, arguments
`0 0 0 350000`, and CoreMark's elapsed time around `iterate`. All twelve runs
exceeded ten seconds and validated the seed, list, matrix, state and final CRCs
(`e9f5 / e714 / 1fd7 / 8e3a / 382f`).

## Loops and matrices

Median warm **elapsed milliseconds per batch**, eight pairs per row, **lower is
better**. The last column counts pairs where FrostJIT took less time.

| Work per iteration or batch | FrostJIT | Waydroid libndk | FrostJIT time vs libndk | FrostJIT faster |
|---|---:|---:|---:|---:|
| Four dependent FP64 fused multiply-adds | 429.606 | 431.810 | −0.5% | 3/8 |
| Eight independent FP32 fused multiply-adds | 174.242 | 114.652 | +52.0% | 0/8 |
| Eight independent four-lane FP32 NEON FMLAs | 65.072 | 62.875 | +3.5% | 0/8 |
| Doom loop: indexed vector multiply and negate twice | 132.075 | 267.786 | −50.7% | 8/8 |
| 4×4 FP32 tile: 16 indexed vector FMAs | 266.282 | 470.183 | −43.4% | 8/8 |
| 4,096 complete 64×64 FP32 products | 239.422 | 231.093 | +3.6% | 0/8 |
| 512 complete 128×128 FP32 products | 219.794 | 160.510 | +36.9% | 0/8 |
| Mixed C: hash, memory, scalar FP and NEON | 144.342 | 313.518 | −54.0% | 8/8 |

On the NEON and 64×64 rows libndk won every pair, but the two ranges nearly
touch: 61.3–68.8 ms against 64.0–69.7 ms on NEON, and 224.9–238.2 ms against
231.2–246.6 ms on 64×64. On the dependent FP64 loop the two are level.

Same method as December 14: `CLOCK_MONOTONIC` inside the guest, the first call to
each loop and matrix size timed separately, and the same seeds and warm-up
counts. All 128 comparisons (64 per translator: five loops, two matrix sizes and
the mixed loop in each of eight rows) matched the stored QEMU and scalar `fmaf`
references byte for byte, as on December 14.

## FrostJIT since December 14

FrostJIT medians against the December 14 table, same loops. Waydroid's medians
moved by less than 4% on every loop except the independent FP32 one (114.7 ms
now, 128.7 ms then).

| Work per iteration or batch | December 14 | Now | Change |
|---|---:|---:|---:|
| Four dependent FP64 fused multiply-adds | 429.233 | 429.606 | +0.1% |
| Eight independent FP32 fused multiply-adds | 171.898 | 174.242 | +1.4% |
| Eight independent four-lane FP32 NEON FMLAs | 113.829 | 65.072 | −42.8% |
| Doom loop | 131.550 | 132.075 | +0.4% |
| 4×4 FP32 tile | 270.538 | 266.282 | −1.6% |
| 4,096 complete 64×64 FP32 products | 264.273 | 239.422 | −9.4% |
| 512 complete 128×128 FP32 products | 235.789 | 219.794 | −6.8% |
| Mixed C | 172.739 | 144.342 | −16.4% |

We did not test which of the 68 commits caused each change. The
[floating-point report](fp-mixed-2026-12-14.md) describes the NaN-check grouping
that moved NEON earlier.

## Conditions and limits

- Ryzen 7 5800X3D, Linux, performance governor on CPU 3 (read after the run).
  FrostJIT ran under `taskset -c 3`. Android runs used `taskset 8` inside
  Waydroid, which is the same logical CPU. CPU 11, its sibling, averaged 1.19%
  busy over the run. Load average was about 1.5 at the start and the end.
  Nothing else was isolated. No profiler.
- **Bifrost:** revision `eb0f3b9b`, release SDL/GL build, with no uncommitted
  source changes. Disk cache off (`BIFROST_JIT_DISK_CACHE=0`), no other
  `BIFROST_` or `LD_` variables. It ran with `--rootfs` and `--guest-ld`
  against the Asgard Android rootfs, as on December 14.
- **Waydroid:** Android 13 (API 33) with `libndk_translation`. The runner,
  `libndk_translation.so` and Android's libc have the same SHA-256 as on
  December 14. The container was frozen when we started. We unfroze it over
  Waydroid's D-Bus service and turned on `stayon` in the guest so Android would
  not suspend and refreeze it. The container was still running and awake at the
  end. Afterward we restored `stayon`, deleted the guest files and froze the
  container again.
- Process maps confirmed `libndk_translation.so` and the guest executable in
  every translated Waydroid run, and the native x86-64 executable with Android's
  Bionic libc and no translator in every native run. FrostJIT CoreMark runs
  confirmed CPU 3 affinity.
- The loaders and Bionic libraries differ between FrostJIT and Waydroid, so this
  comparison doesn't isolate the JIT. It tests Waydroid's program runner, not
  an Android app.
- Elapsed time, not thread CPU time. Four CoreMark rounds and eight rows per
  loop from one session. These are finite inputs and don't test every
  floating-point exception or intermediate result.

<details>
<summary>SHA-256 fingerprints</summary>

The guest executables and Waydroid files are the ones listed in the
[December 14 report](waydroid-2026-12-14.md). They were checked again on the
guest before the run.

```text
d0e186efccc6957a1df6f809925fda516ccbb203801b882248325f56c897ac6b  Bifrost executable
```

</details>
