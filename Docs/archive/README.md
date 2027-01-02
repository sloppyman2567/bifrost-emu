# Earlier releases and investigations

These notes record older builds and dated measurements. For current instructions, use the [guides](../README.md)
or the [developer reference](../Development/README.md).

## Releases

[Current changelog](../Project/CHANGELOG.md) · [2.0.0 alpha 2](CHANGELOG-2.0.0-alpha.2.md) · [2.0.0 alpha 1](CHANGELOG-2.0.0-alpha.1.md) · [1.x](CHANGELOG-1.x.md)

## Engineering notes

- [Android runtime](ANDROID_RUNTIME-history.md) and [test history](TESTS-history.md)
- The long versions of the [Android runtime reference](ANDROID_RUNTIME_REFERENCE-2027-01-02.md) and the [Asgard developer reference](ANDROID_APK_REFERENCE-2027-01-02.md), as they were before January 2, 2027
- [Solar Smash banner retention and the Surface comparison](ANDROID_RUNTIME-history.md#solar-smash-banner-memory-2026-12-15)
- [FrostJIT history](../../External/frostjit/Docs/archive/JIT-history.md) and [the 2.0.0 beta 3 guide](../../External/frostjit/Docs/archive/JIT-guide-2.0.0-beta.3.md)
- Game investigations: [Doom 3](apps/doom3-history.md), [Neverball](apps/neverball-history.md), [vkQuake](apps/vkquake-history.md)
- Roadmap snapshots: [December 29, 2026](roadmap-2026-12-29.md), [November 25, 2026](roadmap-2026-11-25.md) and [November 3, 2026](roadmap-2026-11-03.md)

## Benchmark evidence

Start with [current performance results](../Development/PERFORMANCE.md). These reports keep the original conditions and raw comparisons:

### Startup and translated code

- [Graphics registration at startup](perf/graphics-startup-2026-12-15.md)
- [Melon Sandbox first frame with an empty and a populated cache](perf/melon-startup-2026-12-14.md)
- [Register passing on hot Carry side exits](../../External/frostjit/Docs/archive/JIT-history.md#pass-registers-from-hot-carry-side-exits-2026-12-14)
- [Tagged scalar addresses](perf/tagged-scalar-addresses-2026-12-14.md) and [32-bit shift results](perf/w-shift-extension-2026-12-14.md)
- [Pinned countdown replay](../../External/frostjit/Docs/archive/JIT-history.md#reuse-the-pinned-countdown-in-disk-records-2026-12-15) and [overwritten flags](../../External/frostjit/Docs/archive/JIT-history.md#skip-dead-flag-saves-in-recorded-arithmetic-2026-12-15)

### Image decoding and compression

- JPEG [indexed widening multiplies](perf/jpeg-indexed-widening-2026-12-15.md) and [RGB stores](perf/jpeg-st3-2026-12-15.md)
- [PNG byte differences](perf/png-unsigned-byte-widen-2026-12-15.md)
- [DEFLATE branch flags](perf/deflate-branch-flags-2026-12-15.md) and [zstd rotates](perf/zstd-rotate-2026-12-15.md)

### Cross-engine comparisons

- [Reported CPU vendor in a controlled Android VM](perf/android-cpu-vendor-2026-12-14.md)
- [Fresh-boot Linux and Android comparisons](perf/fresh-2026-12-14.md)
- [Matched `-O2` Linux CoreMark](perf/coremark-2026-12-14.md) and [the December 15 rerun with `-O2` and `-O3` builds](perf/linux-coremark-2026-12-15.md)
- [CoreMark and small programs on December 18](perf/coremark-and-small-programs-2026-12-18.md), with an A/B against the December 15 build
- [Floating-point, NEON and mixed workloads](perf/fp-mixed-2026-12-14.md)
- [Waydroid libndk and native Android CoreMark](perf/waydroid-2026-12-14.md), [the December 15 rerun](perf/android-frostjit-waydroid-2026-12-15.md) and [Bifrost 2.4.0](perf/android-waydroid-2026-12-25.md)
- [Android CoreMark: cache off, recording and replay](perf/android-coremark-cache-2026-12-15.md)
