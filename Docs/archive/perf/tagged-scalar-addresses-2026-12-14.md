# Reuse a tagged scalar load's address temporary (2026-12-14)

Compared with `f3c919ea` on a Ryzen 7 5800X3D, CPU 3, serial alternating pairs.
The guest was compiler-generated AArch64 Android code (NDK r30, Clang 21, API 21,
dynamic Bionic). Runs used `--android-runtime` with tagged addresses and a primed
disk cache, separate cache keys per emulator build. No profiler was enabled during timing.
The minimal test rootfs lacked a generated linker configuration; the Bionic linker
started both builds with the same warning.

## What changed

In a byte-score lookup, `LDRB W12,[X11],#1` advances the input pointer, then
`LDRB W12,[X8,X12]` indexes a score table. The latter adds the index in a private
temporary. Masking that temporary directly replaces `lea; mov; and` with `lea; and`.
The first load and both guards remain. This applies to recorded code even on BMI2
hosts. Ordinary fresh BMI2 code uses `bzhi` and did not change in the checked cases.

## Placement control

Each binary contained 256 distinct functions with this lookup body:

```c
unsigned total = 0;
while (remaining > 8) {
    total += scores[*p++];
    remaining -= 8;
}
return total + scores[*p & ((1u << remaining) - 1)];
```

Here `p` points to unsigned bytes, `remaining` is an unsigned short and `scores`
holds 256 unsigned bytes. For each copy the harness measured the first call separately,
warmed with 25 calls, then timed 3,800 calls, rotating the input offset over 256
positions and checking sums against a reference. The table gives median paired
changes in guest thread CPU time over 12 pairs; negative means faster. The last
column adds the measured first calls, not the untimed warmup or process startup.

| Flags | Input bits | Warm | Faster pairs | First calls + warm |
|---|---:|---:|---:|---:|
| -Os | 11 | +0.70% | 5/12 | +0.68% |
| -Os | 17 | −0.91% | 10/12 | −0.35% |
| -Os | 137 | −2.00% | 12/12 | −1.46% |
| -Oz | 11 | +0.42% | 6/12 | +0.36% |
| -Oz | 17 | +0.53% | 5/12 | +0.38% |
| -Oz | 137 | −1.11% | 10/12 | −1.08% |

The first calls alone were 1.17% slower at `-Os` / 137 bits and 0.06% slower
at `-Oz` / 137 bits. They include dispatch and cache lookup as well as execution.
Single-placement results varied: the `-Os` 17-bit case improved 3.58% (10/10)
but 137 bits was flat (+0.13%, 4/10 faster). Separate process counters for
`-Os` 137 bits fell from about 576 to 557 retired host instructions per call after
subtracting a matched warmup-only run. Fewer instructions do not guarantee less time.
These are synthetic lookup costs, not measured game FPS or a new native ratio.

## Translation cost

A separate cold-recording run used a new cache directory per process, the
`-Os` 137-bit bank and verbose JIT diagnostics. Across 12 alternating pairs,
the JIT reported median total compile times of 61.50 and 61.74 ms for about
6,200 blocks each (9.95 vs 9.93 µs per block). The median paired per-block
change was −0.25%, with two candidate outliers above +10%. This includes
loader and harness blocks, not isolated emitter time; no clear compile win.

## Broader control

All eight 220,000-iteration Android r30 CoreMark runs validated with matching
checksums. Four primed-cache pairs took 14.34/14.64, 26.33/14.69, 16.64/15.02
and 14.88/14.88 seconds (baseline/change). The baseline spread was too high
to draw a throughput conclusion. A short verbose diagnostic confirmed over
5,000 cache hits on both builds and no cache validation errors, but did not
explain the slower runs. It was not a valid-length CoreMark score.

## Correctness checks

The JIT differential and threaded tests and disk-cache suite passed. Tagged indexed
loads with the destination also serving as base retained the original tagged GPR,
NZCV, fault PC and normalized fault address under both direct host-fault redirection
and software page checking, single- and multi-threaded. In disassembly controls,
only the dying base changed on the mask path; live bases, post-indexed loads,
nonzero displacements, vector loads, LDP and LDAR retained their instruction sequences.

`jit_guard_stubs` exercises a tagged `ldr x9,[x9,x1]` that overwrites its base.
Run the Linux guest both normally and with `BIFROST_NO_BZHI=1` to check the
mask path. The new case verifies success and the saved PC, tagged X9 and NZCV
at a protected page and, when available, a missing userfaultfd page.
