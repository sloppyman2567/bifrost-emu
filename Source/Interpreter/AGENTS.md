# Decoder and reference interpreter

`Decoder/` extracts AArch64 instruction fields for both execution engines.
`Core/` implements integer/control-flow reference execution; `FloatSIMD/`
contains scalar FP and SIMD families. Entry points are free functions in
`Core/Interpreter.hpp` (`interp_execute`, `interp_execute_fp`,
`interp_execute_branch`); they use an `ExecutionContext` only (memory, syscall,
signal, halt, cache invalidation, BRK verbosity), not `Emulator`. Bifrost's
`Emulator::step` calls `interp_execute`; the standalone `frost::CPU` calls the
same functions. Never call `Emulator` members from interpreter code; add a host
hook to `ExecutionContext` instead. Read [the JIT guide](../../Docs/JIT.md)
before changing shared decode contracts or JIT-facing instruction behavior.

- Preserve input values before destination or writeback updates, including
  register aliases, BLR X30 and faulting pre/post-indexed accesses.
- Unsupported encodings raise DecodeError/SIGILL. Never silence a missing
  instruction with a successful no-op. The decoder's `fp_decode` allocation
  predicates define the advertised CPU profile (AT_HWCAP); change them
  together with `frost::kLinuxHwcap` (`Include/FrostJIT/FrostCPU.hpp`), and check them with the coverage sweep.
- Register 31 as SP or XZR is decided once, in the decoder's `reads_sp`/`writes_sp`; both engines take it from there
  (add/subtract immediate and extended register read SP, flag-setting forms included; shifted register reads XZR).
  A word with a reserved or unadvertised field (ADDG/SUBG, FlagM, FP16, FP8) must fail to decode, not run as its
  neighbour. `Scripts/Testing/sequence_fuzz.py` compares both engines with QEMU, which `make verify` cannot do.
- `DC ZVA` decodes as `MSR_SYS` like cache maintenance, but it is a 64-byte zero store (`is_dc_zva`): the interpreter writes
  it, the translator emits plain stores, and neither invalidates code. `DCZID_EL0` allows it, so libc `memset` uses it.
- AdvSIMD scalar forms that are their vector operation on element 0 belong in
  `kScalarLaneForms` (`FloatScalar.cpp`), not in a second implementation.
  Saturating integer lanes set FPSR.QC.
- Keep element width, signedness, Q=0 upper-half rules, FP special values and
  rounding explicit. Compare a failing case with Arm semantics or an independent
  reference before relying on agreement between the two Bifrost engines.
- Tests live in `Tests/Unit/`, `Tests/Apps/` and `Tests/Asm/`; run the interpreter
  as well as JIT verification for a shared decoder or semantic change.
- Literal loads use the shared `pc_relative`/displacement contract. Decode-cache
  hits require both the PC and freshly fetched instruction word to match.
- Paired/vector operations capture all inputs before writes; both source vectors
  contribute to Q=0 pairwise integer operations. Do not infer all Q=0 semantics
  from the behavior of a different instruction family.
- FP lanes use the shared ARM semantic helpers for NaNs, signed zero, rounding
  and saturation. Keep the reference implementation independent of native x86
  lowering; agreement between two copies of one bug is not a reference result.
