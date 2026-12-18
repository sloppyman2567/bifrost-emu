# frost-run

`frost-run` runs a static AArch64 Linux program on the CPU core alone (`libfrostjit.a`), so the core can run the JIT
fixtures without Bifrost. What it is and how to run it: [the JIT guide](../../Docs/Development/JIT.md#standalone-cpu-library)
and [TESTS.md](../../Docs/Development/TESTS.md).

## Ownership

- `FrostRun.cpp`: the command line (`frost-run [--no-jit] PROGRAM [ARGS...]`).
- `GuestImage.cpp`: `AddressMap`, the static ELF loader and the Linux initial stack (auxv, `frost::kLinuxHwcap`).
- `GuestProcess.cpp`: guest threads, the pause before memory changes and the syscalls.
- `Scripts/Testing/test_frost_run.sh` (`make test-frost-run`, in `make verify`): runs the fixtures and owns the list of
  fixtures that need `bifrost-emu`.

## Local Contracts

- Use only the public API (`Include/FrostJIT/FrostCPU.hpp`). The Makefile builds these files without `-ISource`, so an
  internal header fails to compile. If the runner needs something the API lacks, add it to the API (Machcompat gets it too).
- Never invent kernel behaviour. A syscall, flag or signal delivery the runner doesn't implement ends the run with
  `kUnsupportedExit` (125) and names what was missing; return an error only where Linux returns that same error.
- `map`, `unmap`, `protect` and `create_vcpu` run inside `paused()`, which stops every thread executing guest code
  first (the API requires it). Data reads and writes go through `host_read_ptr`/`host_write_ptr`, never `write()`, which
  fails while siblings run.
- Signal handlers are recorded but never run; a fault that would reach one exits 125. Without a handler the runner
  exits 128 + the signal number, like a shell reports a killed process.
- The layout mirrors Bifrost's low region (static-PIE base 0x400000, mmap from 256 MiB, stack top 1008 MiB) and stays
  below 512 GiB, the smallest guest window.

## Work Guidance

- Every `Tests/Unit/jit_*.c` fixture runs here by default. A new fixture that needs signal delivery, fork, files or
  timers goes on `needs_bifrost` in `test_frost_run.sh`, with its reason group; a fixture that can skip that part takes
  an argument in `fixture_args` instead.
- To support a new syscall, add it only when a fixture needs it, follow the AArch64 numbers in `asm-generic/unistd.h`,
  and check a fixture that uses it gives the same output under `bifrost-emu`.
- Threaded fixtures here never change memory while other threads run translated code; `bifrost-emu` covers that race.

## Verification

```sh
make frost-run test-frost-run
```

It runs each fixture with the JIT and with `--no-jit` and checks that every fixture ran in both modes. After changing the
runner, also compare its output with `bifrost-emu` on the fixtures it ran.

## Child DOX Index

None.
