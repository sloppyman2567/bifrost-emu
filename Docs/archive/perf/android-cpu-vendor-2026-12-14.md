# Android translation under two reported CPU vendors

December 14, 2026 · [Earlier Android measurements](fresh-2026-12-14.md)

This is an isolated QEMU 11.1.3/KVM experiment on the Ryzen 7 5800X3D, not
a Waydroid retest. One vCPU was pinned to host CPU 3. The offline RAM-only
guest used Android 13 Bionic files and the same Houdini build in each boot.
Both boots exposed the host CPU model, with the virtual PMU and
`arch-capabilities` disabled, and reported either `AuthenticAMD` or
`GenuineIntel`. The runner verified the vendor and matching CPUID leaf 1
and leaf 7 values. The host CPU and live Waydroid installation were not changed.

## CoreMark and compiled mixed workload

| Workload | Reported vendor | Native x86-64 | ARM64 via Houdini | Share of native |
|---|---|---:|---:|---:|
| CoreMark, iter/s | AMD | 32,531 | 14,517 | 44.6% |
| CoreMark, iter/s | Intel | 31,564 | 23,747 | 75.3% |
| Mixed integer + FP/NEON, ms | AMD | 41.81 | 966.74 | 4.3% |
| Mixed integer + FP/NEON, ms | Intel | 41.89 | 939.90 | 4.5% |

The CoreMark figures use identical NDK r30 `-O3` Android ARM64 and
x86-64 builds across vendor settings and 350,000 iterations in each
measured process. Two counterbalanced pairs, with both cases clearing
ten seconds; the table uses medians and the median of within-boot
native-normalized results. Intel reporting increased translated
throughput about **1.64×**. All runs matched the seed, list, matrix, state
and final CRCs (`e9f5/e714/1fd7/8e3a/382f`). Two initial unequal-iteration
smoke runs were excluded.

The mixed workload used 12 counterbalanced pairs. Median within-pair
translated time was **0.40% lower** with Intel reported. Adjusting each
run against its native control gave **0.01% higher** median time and six
wins in twelve pairs. The column medians are affected by run-to-run
drift and are not the estimate of the vendor effect. All 24 translated
output payloads matched the reference, excluding timestamps.

## FrostJIT context for the same ARM64 binaries

| Workload | FrostJIT, outside KVM | Houdini AMD reporting, in KVM | Houdini Intel reporting, in KVM |
|---|---:|---:|---:|
| Android CoreMark, iter/s (higher is better) | 17,526 | 14,517 | 23,747 |
| Compiled Android mixed, ms/batch (lower is better) | 146.71 | 966.74 | 939.90 |

The FrostJIT CoreMark result comes from the earlier [Android CoreMark
comparison](fresh-2026-12-14.md), using the same NDK r30 ARM64 executable
and 350,000 iterations. The FrostJIT mixed result comes from the
[rebuilt checkout test](../../../External/frostjit/Docs/archive/JIT-history.md#clear-upper-lanes-on-mixed-fp-writes-2026-12-14),
using the same ARM64 mixed executable and 16 counterbalanced pairs against
the older FrostJIT build. Both ran on the same physical Ryzen, but FrostJIT
ran directly on Linux and the vendor comparison ran in a KVM guest.
Treat the table as context, not a matched head-to-head or a game ranking.
No FrostJIT result is included for this pointer-chase executable.

## Random dependent pointer chase

Both architectures used the same compiled C benchmark, with the same
random cycle and node layout. Timed samples follow a warmup. Each native
and translated run checked its final node. Numbers are median ns/load,
six timed samples per cell from two boots of each vendor setting.

| Working set | AMD native | AMD translated | Intel native | Intel translated |
|---|---:|---:|---:|---:|
| 16 KiB | 0.94 | 0.94 | 0.94 | 0.94 |
| 128 KiB | 2.49 | 2.49 | 2.48 | 2.48 |
| 1 MiB | 9.75 | 9.69 | 9.72 | 9.73 |
| 8 MiB | 12.13 | 12.14 | 12.17 | 12.15 |
| 64 MiB | 16.53 | 19.65 | 15.96 | 18.98 |

The 64 MiB samples varied much more than the smaller sets. These are
dependent-load latency measurements, not memory throughput or game
frame times.

## Code observation

A separate CoreMark code capture matched the emitted linked-list reversal
loop to ARM64 offset `0x181c`. Both settings kept loop values in x86
registers. The AMD setting wrote state back and entered a guest-PC
lookup after that loop. The Intel setting wrote state back but used a
patched jump slot to enter the next translated block. That is block
chaining at the observed edge, not evidence of joint register
allocation across a larger region. The lookup appeared in 29 of 128
diagnostic samples with AMD reported and zero of 128 with Intel
reported. Those samples do not attribute the entire CoreMark difference.

## Build identities

SHA-256 prefixes: Android CoreMark ARM64 `3f225922e78c88a3`, native
`bdba78c2c4ee7d95`; mixed ARM64 `f55812077bd09904`, native
`5f46dd1e778fcd91`; pointer chase ARM64 `7afe1a4b4b3c68ae`, native
`ebb74865998956e8`; tested translator `5ef64035ec89bca3`.
