# Earlier releases and investigations

These notes record older builds and dated measurements. For current instructions, use the [guides](../README.md)
or the [developer reference](../Development/README.md).

## Releases

[Current changelog](../Project/CHANGELOG.md) · [2.0.0 alpha 2](CHANGELOG-2.0.0-alpha.2.md) · [2.0.0 alpha 1](CHANGELOG-2.0.0-alpha.1.md) · [1.x](CHANGELOG-1.x.md)

## Engineering notes

- [Android runtime](ANDROID_RUNTIME-history.md) and [test history](TESTS-history.md)
- [FrostJIT history](JIT-history.md) and [the 2.0.0 beta 3 guide](JIT-guide-2.0.0-beta.3.md)
- Game investigations: [Doom 3](apps/doom3-history.md), [Neverball](apps/neverball-history.md), [vkQuake](apps/vkquake-history.md)
- Roadmap snapshots: [November 25, 2026](roadmap-2026-11-25.md) and [November 3, 2026](roadmap-2026-11-03.md)

## Benchmark evidence

Start with [current performance results](../Development/PERFORMANCE.md). These reports keep the original conditions and raw comparisons:

- [Fresh-boot Linux and Android comparisons](perf/fresh-2026-12-14.md)
- [Matched `-O2` Linux CoreMark](perf/coremark-2026-12-14.md)
- [Floating-point, NEON and mixed workloads](perf/fp-mixed-2026-12-14.md)
- [Waydroid libndk and native Android CoreMark](perf/waydroid-2026-12-14.md)
- [Android CoreMark: cache off, recording and replay](perf/android-coremark-cache-2026-12-15.md)
