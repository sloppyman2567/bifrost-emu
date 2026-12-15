# Android CoreMark with an empty and a populated cache (2026-12-15)

Ryzen 7 5800X3D, CPU 3, performance governor, revision `a8a059f1`, release
`fd5715c6`. We reused the [Android r30 executables](waydroid-2026-12-14.md), not
the earlier scores. Both were built with Clang 21 at `-O3`. SHA-256 prefixes:
`3f225922` (ARM64), `bdba78c2` (x86-64). Each round included a new native run
through the local x86-64 Bionic linker and libc (`62d90523`) without starting
Waydroid or using ARM translation. All four processes used the 2K heap build
with arguments `0 0 0 400000`.
The ARM64 runs used Bifrost's `--android-runtime`
with an isolated Bionic root. The generated linker configuration was absent;
both loaders warned and ran normally.

| Process | Median iterations/s | Relative to native | Range | Median process CPU (s) |
|---|---:|---:|---:|---:|
| x86-64 Bionic, native | 33,505 | 100.00% | 32,704–33,770 | 11.777 |
| FrostJIT, disk cache off | 19,031 | 56.80% | 17,812–19,765 | 20.726 |
| FrostJIT, empty disk cache | 13,799 | 41.19% | 13,692–14,169 | 28.385 |
| FrostJIT, second process | 17,990 | 53.69% | 17,151–18,228 | 22.013 |

Six rounds covered all orders of native, cache off and first record. A fourth
process in each round reused that round's newly recorded cache. It ran with
normal compaction, not an advance merge. No instrumented runs primed the cache.
Percentages in the table divide the medians. The host file cache was warm.
There was no reboot or change to system settings. CPU 11,
the sibling, was not isolated (0.33–4.61% busy).
All 24 scored processes exceeded ten seconds and validated all five CRCs
(`e9f5 e714 1fd7 8e3a 65c5`).

The second process scored +28.58% versus first record (6/6 faster)
and −5.21% versus cache off (slower in all six), by median paired change.
These are timed kernel scores. Process CPU includes the loader and shutdown.
Elapsed time exceeded process CPU by up to 1.47 s, so the
table includes every run rather than filtering slow samples. The second process
used 6.21% more CPU time versus cache off by paired median.
This measures sustained work, not startup, game FPS or an official EEMBC score.
