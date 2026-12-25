# FrostJIT

FrostJIT 1.3.0 is an ARM64 CPU library for x86-64 Linux, and one of the fastest we've tested. It's the CPU core of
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
| Quick start | New code, running as soon as possible | No |
| Lean | New code, with the usual optimizations | Yes |
| Carry | Code that runs often: values stay in registers between blocks | Yes |
| Regions | The busiest paths, through calls and returns as one piece | No |

New code starts in quick start or Lean, so a piece of code goes through three of them at most.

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

Public domain, under the [Unlicense](LICENSE).
