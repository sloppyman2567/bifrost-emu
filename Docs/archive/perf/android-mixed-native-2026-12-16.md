# Mixed Android workload against native

December 16, 2026 · [Performance overview](../../Development/PERFORMANCE.md#mixed-android-workload-against-native) ·
[Earlier Android measurements](fresh-2026-12-14.md#android--dynamically-linked-executables)

FrostJIT took **148.20 ms** per warm batch by median, versus **41.90 ms**
on native x86-64. The median of the 24 within-pair throughput ratios
was **28.14% of native**. The middle half was 27.91–28.56%, and the full
range was 27.56–29.59%. This run does not substantiate a 30.3% figure.

| Runtime | Median ms | Observed range, ms |
|---|---:|---:|
| FrostJIT | 148.20 | 143.95–153.40 |
| Native Android x86-64 | 41.90 | 40.75–44.09 |

## What ran

- The same compiled mixed workload as the December 14 comparison: integer
  hashing, memory access, scalar FP and SIMD on a changing 64 KiB buffer.
  Four seeds; 2,048 warm-up sweeps and 16,384 timed sweeps of 1,024 records
  per run. Both drivers use `CLOCK_MONOTONIC`, so this is elapsed time
  within the batch, not thread CPU time or launch time.
- Both Android API 21 executables match the earlier saved SHA-256
  fingerprints. Both kernels are Clang 23.1.5 `-O3` from the same C
  source, with contraction off and explicit fused operations. The
  ARM64 kernel targets ARMv8-A; the native kernel uses `-march=znver3
  -mprefer-vector-width=128`. Rechecked the native executable's
  disassembly: no YMM or ZMM operands. Same source and the same vector
  width do not mean the two backends emit the same instruction sequence.
- Ryzen 7 5800X3D, CPU 3, performance governor. Fresh processes ran one at
  a time, alternating native-first and FrostJIT-first for each seed.
  The desktop remained in use. Of 24 pairs, 23 had at most 15% activity
  on the sibling hardware thread in both runs.
- The tested emulator was the SDL/GL release binary from
  `7591c6d43570b1adc085cedba58aa985e6433d77`, matching the checkout
  executable byte for byte at `87c72f15620866b81b7a94bae66bf274fb39f0dd`.
  These revisions have identical `Source/`, `Include/` and Makefile
  contents. Default JIT, no profiler, disk cache off. FrostJIT used the
  Android rootfs and guest loader; native ran against the x86-64 Bionic
  files in a read-only namespace, outside the live Waydroid session. No
  libndk numbers were taken. The Bionic libraries and loaders differ,
  so this isn't purely a comparison of generated machine code.
- All 48 timed outputs matched the complete 65,552-byte non-timing QEMU
  output for the same seed. A fresh QEMU 11.1.3 run on the exact ARM64
  executable also matched each of the four saved references. An optional
  full Bifrost interpreter run exceeded a separate 20-second cap and
  produced no result; it isn't part of the comparison.

## All pairs

Times are elapsed milliseconds. Relative throughput is native time divided
by FrostJIT time for that pair, not the ratio of the two column medians.

| Seed | FrostJIT, ms | Native, ms | Share of native throughput |
|---:|---:|---:|---:|
| 1 | 147.417 | 40.886 | 27.73% |
| 1 | 148.232 | 42.098 | 28.40% |
| 3 | 153.399 | 44.086 | 28.74% |
| 3 | 148.086 | 42.012 | 28.37% |
| 6 | 150.451 | 41.843 | 27.81% |
| 6 | 148.167 | 42.315 | 28.56% |
| 9 | 149.711 | 42.764 | 28.56% |
| 9 | 151.903 | 42.452 | 27.95% |
| 1 | 149.026 | 41.956 | 28.15% |
| 1 | 148.150 | 41.424 | 27.96% |
| 3 | 146.832 | 41.055 | 27.96% |
| 3 | 150.582 | 41.625 | 27.64% |
| 6 | 148.045 | 42.400 | 28.64% |
| 6 | 149.082 | 42.418 | 28.45% |
| 9 | 149.413 | 42.628 | 28.53% |
| 9 | 150.568 | 41.496 | 27.56% |
| 1 | 149.049 | 41.585 | 27.90% |
| 1 | 150.069 | 42.175 | 28.10% |
| 3 | 146.740 | 43.419 | 29.59% |
| 3 | 145.556 | 40.906 | 28.10% |
| 6 | 147.620 | 40.750 | 27.60% |
| 6 | 144.824 | 41.350 | 28.55% |
| 9 | 143.950 | 41.290 | 28.68% |
| 9 | 146.294 | 41.161 | 28.14% |

<details>
<summary>SHA-256 fingerprints</summary>

```text
c845f5a13013f3b039f2eac059929f0f5917cc1b0ed38d9ffa23a8305b81de23  Bifrost executable
f55812077bd09904582cf54bb82678aafca606601ae5ef0375682dd8e85e6841  mixed Android ARM64
5f46dd1e778fcd91ba6d0f7a999c4c38f3602a4f14f0023febcbdea8cbfa8861  mixed Android x86-64
dc36b5feed26752e8f0758cff8d6dcdd63b1434c03d6692b58ba5c09399b1d16  ARM64 guest linker
9f1f93bbd186af5c40a93f6ca4425bfdce82b7f3b9c730e59bb5c7fa598593cf  ARM64 guest libc
3076dafea3e7c18e154950f0dc30e8493c67a5a25d7d7121b0d60a468ba6fb2f  native Bionic linker
62d905230e6744f8185049f411e2cca7fa72eebebba083ee955b110686be23c5  native Bionic libc
```

</details>
