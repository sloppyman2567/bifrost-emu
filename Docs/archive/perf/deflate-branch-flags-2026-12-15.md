# Immediate ANDS and the branch after a native scalar load (2026-12-15)

An AArch64 immediate ANDS can set NZCV and write a register. For a small
encodable mask, FrostJIT now takes both results from the host AND rather than
emitting its own TEST and materializing the flags before another AND. On a
flag-neutral, already-unguarded scalar load followed by B.cond, the fault path
still receives the eagerly saved architectural flags. The success path can
branch on those same host flags, without testing NZCV in memory again.
Tagged, checked, writeback and FP accesses do not take this fast path. No
memory check, host fault site, recovery stub or cache admission rule changed.

## Direct measurements

Zen 3 Ryzen 7 5800X3D, CPU 3 pinned, performance governor, GCC 16.2 AArch64
client, local AArch64 libz 1.3.1. The client repeatedly calls the real
streaming inflate API. The texture input is the DEFLATE stream from a 6 MiB
source-generated RGBA asset. The second input is a gzip archive of this
project's local FrostJIT source and two generated assets. The control is a
highly repetitive tile stream. All unpacked byte hashes matched QEMU using
the same guest binary. BIFROST_JIT_DISK_CACHE=0 for timing. Each row
comes from 20 balanced-order pairs; the percentage is the median paired
change in guest thread CPU time, not the ratio of the rounded medians.

| Decode | Input and output chunk limit | Baseline | Candidate | Paired change | Faster |
| --- | ---: | ---: | ---: | ---: | ---: |
| texture | 1 MiB | 20.610 ms | 20.306 ms | −1.70% | 19/20 |
| texture | 32 KiB | 23.867 ms | 23.514 ms | −1.42% | 18/20 |
| source+asset archive | 1 MiB | 10.865 ms | 10.731 ms | −1.98% | 16/20 |
| source+asset archive | 32 KiB | 11.979 ms | 11.803 ms | −1.75% | 15/20 |
| repetitive tiles | 1 MiB | 10.814 ms | 10.753 ms | −0.31% | 11/20 |

In the profiled library, the block at libz.so.1+0x9df0 contains
ANDS W2, W2, #0xf; LDRH W20, [X5, #2]; B.EQ. It accounted for 17.34% of user
cycle samples for the texture and 6.65% for the source+asset archive, but
only 0.49% for tiles. The last hot body shrank from 454 to 434 bytes.
The standalone ANDS or host-flag changes were mostly flat. For this
sequence, the branch change cannot fire on its own: the old second
AND destroys the flags produced by the TEST.

These are Linux DEFLATE results, not a general speed or game FPS claim.

A separate 10-pair repeat of the final build gave −1.06% and −1.88% for the
texture, −2.05% and −2.57% for the archive, and +0.50% for repetitive tiles.
Eight PMU pairs on the first candidate gave −2.55% cycles and −1.77%
instructions for the texture, and −3.39% cycles and −0.72% instructions
for the archive. The first-process texture test was inconclusive: −0.51%
CPU and −0.89% wall across 24 pairs with both faster and slower runs.

Android r30 CoreMark is not a speed claim. At 220,000 iterations six pairs
were +1.98% process CPU and −1.34% wall. A 72,000-iteration diagnostic
flipped the CPU direction (−1.23% across eight pairs, large per-pair
swings) with +0.0006% retired instructions. All five CRCs agreed within
each run length. All 783 compiled bodies in the sampled guest executable
matched after removing address relocations, including each hot matrix,
list, parser and CRC form. The larger tagged mixed workload was +0.90%
in the first comparison (7/16 faster); it did not establish a slowdown.

The permanent NZCV test exercises carry, no-borrow and signed overflow
at a normal load and its fault, then checks the real branch. QEMU and
FrostJIT both passed. Differential and threaded checks passed. A separate
untagged copy of the fault/branch fixture passed first recording, replay
and verification. The regular relocated fixture matched 350 records at
its shifted mapping and reused 355.
