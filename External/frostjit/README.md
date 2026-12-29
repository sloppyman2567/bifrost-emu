# FrostJIT

FrostJIT 1.5.4 is one of the fastest ARM64 CPU libraries for x86-64 Linux. It's the CPU core of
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

CoreMark on one core of a Ryzen 7 5800X3D, FrostJIT 1.3.0 on its own runner (`frost-run`), December 25, 2026:

| | Iterations per second | Share of native |
|---|---:|---:|
| Native x86-64 | 37,752 | 100% |
| FrostJIT, regions on | 20,974 | 56% |
| FrostJIT | 20,430 | 54% |
| QEMU 11.2.0 | 9,211 | 24% |

That's 2.2 times QEMU. In Bifrost it's also 19% ahead of Waydroid's translator on Android CoreMark. Bifrost's
[performance page](https://github.com/sloppyman2567/bifrost-emu/blob/main/Docs/Development/PERFORMANCE.md) has more tests, including the ones
where others are faster, and the [JIT history](Docs/archive/JIT-history.md#coremark-on-frost-run-2026-12-25) says how this one was run.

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
fixture on `frost-run` with the JIT and with the interpreter. Add `BUILD_PROFILE=debug` for an ASan and UBSan build.

## Docs

- [Embedding](Docs/EMBEDDING.md): the API, threads and shared memory.
- [JIT guide](Docs/JIT.md): how translation works now.
- [JIT history](Docs/archive/JIT-history.md): measurements and approaches that were tried.

## Version

`FROST_VERSION_STRING` in `Include/FrostJIT/frost_cpu.h`, and `frost_cpu_version()` at run time. It's numbered
separately from Bifrost's.

## License

[0BSD](LICENSE): use it for anything, no credit needed.
