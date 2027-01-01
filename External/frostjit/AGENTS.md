# FrostJIT (the CPU core)

AArch64 user-mode CPU for x86-64 Linux hosts: FrostJIT, the reference interpreter, guest memory and the `frost::CPU`
library (`libfrostjit.a`). Bifrost and Idunn embed it. In Bifrost it lives at `External/frostjit/`; everything here
is written relative to this folder.

## Where things are

- [Docs/JIT.md](Docs/JIT.md): **read before any JIT, shared decoder or IR work.** How it works now; keep it short.
- [Docs/EMBEDDING.md](Docs/EMBEDDING.md): the public API and its threading rules. [README.md](README.md): build and test.
- `Docs/archive/`: dated history (the JIT history and an older guide), not required reading.
- `Source/FrostJIT/` (the JIT), `Source/Interpreter/` (shared decoder and reference semantics), `Source/System/Memory/`
  (guest memory), `Source/System/Core/` (the shared headers the core owns, `DecodeCache.cpp`), `Source/FrostCPU/`
  (`frost::CPU`, its C API and the standalone host hooks).
- `Include/FrostJIT/` (public headers), `Include/Bifrost/Types.hpp` (shared types; its include path stays as it was),
  `Include/Generated/` (tables generated from `Tools/CodeGen/`).
- `Tests/Unit/jit_*.c` (guest fixtures), `Tests/Unit/frost_cpu_api.cpp` (API test), `Tests/Host/` (host tests, and FrostInst: `frostinst.txt`, the listing of the code the JIT makes),
  `Tests/FrostRun/` (the runner), `Scripts/Testing/` (the include check and the frost-run suite).

## Host contract

- `frostjit.mk` holds every build rule. This folder's `Makefile` and a host's include it after setting `FROST_DIR`,
  `OBJDIR`, `CXX`/`CXXFLAGS` (with `$(FROST_INCLUDES)`) and `MUSL_CC`; the includer gives the `$(OBJDIR)/%.o: %.cpp`
  rule and `FORCE`. A host compiles `FROST_SOURCES` into its own program; `FROST_CPU_SOURCES` are only in
  `libfrostjit.a`. A rule that names a path in this folder uses `$(FROST_PREFIX)`, and generators run from this folder
  so the paths they write into generated files stay the same in every checkout.
- The core includes only its own headers: `make core-include-check` compiles every source with only `Include/`,
  `Source/` and the generated switch list on the path. It reaches its host through `Runtime/Host/ExecutionContext.hpp` and
  four link-time hooks in `Runtime/Host/HostHooks.hpp` (`report_crash`, `fault_trace_block_pc`,
  `wait_prof_times_translations`, `wait_prof_note_translation`), which a host defines and `Source/FrostCPU/` defines for the standalone library; a new
  hook needs both. Core messages print `[frostjit]`.
- A lock, file read or other wait that a guest thread can meet while it translates gets a part in `Source/System/Core/TranslationTimes.hpp`
  (`lock_for_translation`, `TranslationWait`), or a profile shows it as "stopped, not seen why". Never put one around work.
- Diagnostic switches the core reads go in `Source/System/Core/CoreDebugFlags.hpp` (`dbg()`), not repeated `getenv`
  calls. The JIT disk cache is keyed by the quoted `BIFROST_*` names there, in `FROST_SWITCH_HEADERS` (Bifrost adds
  its `DebugFlags.hpp`) and in `getenv` calls under `Source/FrostJIT`.
- Idunn runs `make frostlib` with `USE_*` and `BUILD_DIR` options and binds the `frost_cpu_*` C API: renaming that
  target, its options or a `frost_cpu_*` function breaks it.
- The version is `FROST_VERSION_*` in `Include/FrostJIT/frost_cpu.h` (`frost_cpu_version()` returns the linked
  library's), separate from Bifrost's and numbered the same way: a minor bump for a release with new things, a major one
  for a milestone or a change Idunn must adapt to. Speedups and fixes alone are a patch bump. Bump it with the host version that ships a change to the
  core's code, and keep the version in the first line of `README.md` in step.

## Working rules

- Start from the concrete failure, trace the first wrong value and compare with a trusted reference (the Arm ARM,
  QEMU). Say which claims were checked against a source and which were only observed in tests.
- Keep correctness first: guest/host address boundaries, mapping and signal semantics, register widths and precise
  fault state. Never tailor behaviour to one host CPU, kernel or benchmark.
- Many checks still run through Bifrost, since they need its Linux layer: `make verify`, `Scripts/Testing/run_tests.sh`,
  `sequence_fuzz.py` and the `Tests/Unit/jit_*.cpp` host tests are Bifrost's. A contract below that names one means the
  Bifrost checkout.
- Work on the speed of generated code starts at FrostInst (`Tests/Host/frostinst.txt`): find the hot ARM code in a profile of a real program, add its
  usual path as an entry, and change the JIT until instructions, reads and writes go down there. Then measure the time, which the listing
  doesn't show: give a loop a `race` line and run `make frostinst-race`. `make frostinst-show CODE='...'` answers what a piece of code compiles to. Write entries yourself in the shape of the real code; don't copy code whose license is stricter than 0BSD.
- Update the docs after the change: the guide says how things work now, history goes to `Docs/archive/`. Sweep for
  stale text before committing: grep every removed or renamed op, function, switch and file, read the comments around
  each edited declaration, and recheck the guide's section, the history and the nearest `AGENTS.md`.
- This folder is the CPU core's own repository, `https://github.com/sloppyman2567/FrostJIT` (`main`). Bifrost keeps it at
  `External/frostjit/` as a git subtree and owns the `frostjit` remote. Give core changes to the core repository first,
  then pull them into Bifrost from its root with `git subtree pull --prefix=External/frostjit frostjit main`. Send
  changes made in Bifrost's `External/frostjit/` back with
  `git subtree push --prefix=External/frostjit frostjit main`. Add the remote once with
  `git remote add frostjit https://github.com/sloppyman2567/FrostJIT.git`.

## Build and validation

In this folder (the fixtures need `MUSL_CC`, an AArch64 musl cross compiler):

```sh
make
make frost-fixtures
make check
```

From a Bifrost checkout, also run `make verify` and the filtered `run_tests.sh` suites in both modes, and build
Idunn's way: `make frostlib USE_SDL2=0 USE_SDL3=0 USE_THUNK_GL=0 USE_MEDIA=0 BUILD_DIR=...`.

## Child DOX Index

- `Source/FrostJIT/AGENTS.md` — compiler, IR, code generation, register allocation and caching.
- `Source/Interpreter/AGENTS.md` — shared decoder and reference instruction semantics.
- `Source/System/Memory/AGENTS.md` — guest mappings, discard and remap, userfaultfd and null pages.
- `Tests/FrostRun/AGENTS.md` — `frost-run`, the runner for static programs on the public API, and its fixture list.
