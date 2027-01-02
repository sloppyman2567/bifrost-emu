# FrostJIT

FrostJIT 1.5.8 is one of the fastest ARM64 CPU libraries for x86-64 Linux. It's the CPU core of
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

CoreMark on a Ryzen 7 5800X3D (8 cores, 16 threads), FrostJIT 1.5.6 on its own runner (`frost-run`), January 1, 2027. Iterations per
second of all threads together:

| Threads | Native x86-64 | FrostJIT | FrostJIT, regions on | QEMU 11.2.0 | FrostJIT's share of native |
|---:|---:|---:|---:|---:|---:|
| 1 | 38,575 | 21,362 | 21,663 | 9,519 | 55% |
| 4 | 152,014 | 83,710 | 85,141 | 38,015 | 55% |
| 8 | 301,061 | 162,037 | 165,115 | 73,514 | 54% |
| 16 | 409,152 | 181,147 | 183,655 | 80,460 | 44% |

That's 2.2 to 2.3 times QEMU. The [JIT history](Docs/archive/JIT-history.md#frostjit-156-on-frost-run-2027-01-01) says how
this was run.

Android CoreMark on the same PC, one thread, against the ARM translator in Waydroid (`libndk_translation`). This is FrostJIT 1.5.6 in Bifrost
2.8.1, January 1, 2027:

| | Iterations per second | Share of native |
|---|---:|---:|
| Native x86-64 | 33,519 | 100% |
| FrostJIT | 22,002 | 66% |
| FrostJIT, regions on | 22,373 | 67% |
| Waydroid | 19,239 | 57% |

This is CoreMark built for Android, and the first table is CoreMark built for Linux. Each was made with a different compiler, and that alone changes the
score. So compare the rows inside a table, not one table with the other.

Three C programs built for Android, in milliseconds (lower is better), from the same day. The native times are from December 14:

| | Native x86-64 | FrostJIT | Waydroid | FrostJIT's share of native | Waydroid's |
|---|---:|---:|---:|---:|---:|
| Mixed: hashing, memory, floating point and vectors | 39.8 | **103.8** | 308.1 | 38% | 13% |
| 64×64 matrix products | 87.3 | **179.6** | 224.9 | 49% | 39% |
| 128×128 matrix products | 95.3 | **145.2** | 155.2 | 66% | 61% |

Frames of a tiny made-up game, with floating point, integers, NEON, a script, memory work and hot loops
([source](https://github.com/sloppyman2567/bifrost-emu/blob/main/Tests/Apps/bench_game.c)). FrostJIT 1.5.6,
January 1, 2027. Microseconds a frame (lower is better) and the share of native speed:

| | Native x86-64 | FrostJIT | The other one |
|---|---:|---:|---:|
| Built for Linux, against QEMU 11.2.0 | 346.4 | **825.0** (42%) | 7,857.3 (4%) |
| Built for Android, in Bifrost, against Waydroid | 343.3 | **738.1** (47%) | 1,114.6 (31%) |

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
fixture on `frost-run` with the JIT and with the interpreter. It also compares the x86 instructions that run for about 300 common
pieces of ARM64 code with [FrostInst](Tests/Host/frostinst.txt), the listing of what FrostJIT makes of them. If you meant to change that code, run
`make frostinst-update` and commit the listing: its diff shows what got longer or shorter. `make frostinst-show CODE='add x0, x1, #16'` prints the x86
code of any ARM64 code, and `make frostinst-race` times the listing's loops beside the version before your change. Add `BUILD_PROFILE=debug` for an ASan and UBSan build.

## Docs

- [Embedding](Docs/EMBEDDING.md): the API, threads and shared memory.
- [JIT guide](Docs/JIT.md): how translation works now.
- [JIT history](Docs/archive/JIT-history.md): measurements and approaches that were tried.

## Version

`FROST_VERSION_STRING` in `Include/FrostJIT/frost_cpu.h`, and `frost_cpu_version()` at run time. It's numbered
separately from Bifrost's.

## License

[0BSD](LICENSE): use it for anything, no credit needed.
