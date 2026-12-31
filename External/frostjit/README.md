# FrostJIT

FrostJIT 1.5.5 is one of the fastest ARM64 CPU libraries for x86-64 Linux. It's the CPU core of
[Bifrost](https://github.com/sloppyman2567/bifrost-emu): a JIT that translates guest code to x86-64 as it runs, a
reference interpreter, guest memory, and the `frost::CPU` API that puts them together as a library.

It has no guest loader, Linux syscalls or graphics. Your program maps memory, loads code and handles the traps. The
[embedding guide](Docs/EMBEDDING.md) shows how, and `Tests/FrostRun/` is a small runner for static Linux programs
built on the API alone.

The host CPU needs SSE4.1 and FMA3, with AVX enabled by the OS.

## Four tiers

The JIT can translate code in four ways, from quick to thorough:

| Tier | What it's for | On by default |
|---|---|---|
| Quick start | New code, running as soon as possible | Yes |
| Lean | New code that quick start doesn't cover, with the usual optimizations | Yes |
| Carry | Code that runs often: values stay in registers between blocks | Yes |
| Regions | The busiest paths, through calls and returns as one piece | No |

New code starts in quick start or Lean, so a piece of code goes through three of them at most.

## Performance

CoreMark on a Ryzen 7 5800X3D (8 cores, 16 threads), FrostJIT 1.5.4 on its own runner (`frost-run`), December 29, 2026. Iterations per
second of all threads together:

| Threads | Native x86-64 | FrostJIT | FrostJIT, regions on | QEMU 11.2.0 | FrostJIT's share of native |
|---:|---:|---:|---:|---:|---:|
| 1 | 38,026 | 20,618 | 21,666 | 9,286 | 54% |
| 4 | 150,477 | 82,163 | 83,635 | 37,356 | 55% |
| 8 | 285,066 | 151,903 | 153,893 | 68,232 | 53% |
| 16 | 364,217 | 167,858 | 171,446 | 73,384 | 46% |

That's 2.2 to 2.3 times QEMU. The [JIT history](Docs/archive/JIT-history.md#coremark-on-frost-run-in-several-threads-2026-12-29) says how
this was run.

Android CoreMark on the same PC, one thread, against the ARM translator in Waydroid (`libndk_translation`). This is FrostJIT 1.5.5 in Bifrost
2.7.0, December 30, 2026:

| | Iterations per second | Share of native |
|---|---:|---:|
| Native x86-64 | 32,633 | 100% |
| FrostJIT | 21,865 | 67% |
| FrostJIT, regions on | 21,185 | 65% |
| Waydroid | 18,521 | 57% |

This is CoreMark built for Android, and the first table is CoreMark built for Linux. Each was made with a different compiler, and that alone changes the
score. So compare the rows inside a table, not one table with the other.

Three C programs built for Android, in milliseconds (lower is better), from the same day. The native times are from December 14:

| | Native x86-64 | FrostJIT | Waydroid | FrostJIT's share of native | Waydroid's |
|---|---:|---:|---:|---:|---:|
| Mixed: hashing, memory, floating point and vectors | 39.8 | **105.1** | 315.6 | 38% | 13% |
| 64×64 matrix products | 87.3 | **182.5** | 230.4 | 48% | 38% |
| 128×128 matrix products | 95.3 | **148.3** | 160.1 | 64% | 60% |

Frames of a tiny made-up game, with floating point, integers, NEON, a script, memory work and hot loops
([source](https://github.com/sloppyman2567/bifrost-emu/blob/main/Tests/Apps/bench_game.c)). FrostJIT 1.5.5,
December 30, 2026. Microseconds a frame (lower is better) and the share of native speed:

| | Native x86-64 | FrostJIT | The other one |
|---|---:|---:|---:|
| Built for Linux, against QEMU 11.2.0 | 345.2 | **846.7** (41%) | 7,747.7 (4%) |
| Built for Android, in Bifrost, against Waydroid | 353.5 | **753.4** (47%) | 1,150.7 (31%) |

Bifrost's [performance page](https://github.com/sloppyman2567/bifrost-emu/blob/main/Docs/Development/PERFORMANCE.md) has more tests.

## Build and test

```sh
make
```

That builds `build/release/libfrostjit.a` and `build/release/frost-run`. Link the library with `-pthread -ldl` and
include `Include/FrostJIT/FrostCPU.hpp` (C++) or `Include/FrostJIT/frost_cpu.h` (C).

The tests run AArch64 programs, so building them needs an AArch64 musl cross compiler:

```sh
make frost-fixtures MUSL_CC=aarch64-linux-musl-gcc
make check
```

`make check` runs the API test, the include check, the native SIMD helper test, the generated-table check, and every
fixture on `frost-run` with the JIT and with the interpreter. It also compares the x86 code that the JIT makes of about 300 common
pieces of ARM64 code with [the listing](Tests/Host/emitted_code.txt). If you meant to change that code, run
`make emitted-code-update` and commit the listing: its diff shows what got longer or shorter. Add `BUILD_PROFILE=debug` for an ASan and UBSan build.

## Docs

- [Embedding](Docs/EMBEDDING.md): the API, threads and shared memory.
- [JIT guide](Docs/JIT.md): how translation works now.
- [JIT history](Docs/archive/JIT-history.md): measurements and approaches that were tried.

## Version

`FROST_VERSION_STRING` in `Include/FrostJIT/frost_cpu.h`, and `frost_cpu_version()` at run time. It's numbered
separately from Bifrost's.

## License

[0BSD](LICENSE): use it for anything, no credit needed.
