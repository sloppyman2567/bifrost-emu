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
  predicates say which features run: a new one gets a `FROST_FEAT_*` bit in `frost_cpu_features()` and a word in
  `test_features` (`Tests/Unit/frost_cpu_api.cpp`). `frost::linux_hwcap()` (`Include/FrostJIT/FrostCPU.hpp`) is the smaller set
  Linux programs are told about. Check them with the coverage sweep.
- Register 31 as SP or XZR is decided once, in the decoder's `reads_sp`/`writes_sp`; both engines take it from there
  (add/subtract immediate and extended register read SP, flag-setting forms included; shifted register reads XZR).
  A word with a reserved or unadvertised field (ADDG/SUBG, PAC, FP8) must fail to decode, not run as its
  neighbour. `Scripts/Testing/sequence_fuzz.py` compares both engines with QEMU, which `make verify` cannot do.
- `decode()` holds the allocation rules both engines rely on. AdvSIMD opcodes that no handler knows still reach the
  interpreter, which raises the error. In the group with bit 31 set (0xCE) only `is_sha3` and `is_sha512` words run: SM3 and SM4 are
  undefined. A new instruction needs its reserved sizes, lanes, shifts and `sf`/`N`
  combinations refused with it, and a pair in `Tests/Unit/jit_unallocated_encodings.c`. Two groups of words that Arm
  leaves to the CPU still run: fields marked should-be-one (LDAR, LDXR) and a pair load with `Rt == Rt2`.
- `decode_system` lists every system instruction EL0 may use, and in which direction, as a `SystemOp`. Anything else is
  undefined: never add a catch-all that reads zero or drops a write. The translator folds constants, runs
  what `is_native_mrs` and `is_native_msr` accept in place (registers, and CFINV/AXFLAG/XAFLAG as `is_flag_op`) and
  sends the rest to the interpreter. EL1 identification registers read as Linux shows them (macOS traps them);
  ID_AA64ISAR0_EL1 takes its crypto fields from `linux_hwcap()`, and the others must stay in step with it.
- `CNTVCT_EL0` is the host's `CLOCK_MONOTONIC` in nanoseconds and `CNTFRQ_EL0` is `kCounterHz`. Change them together.
- `decode()` clears every field first, because interpreter cache slots are reused. When it returns false, the class is
  `UNKNOWN` for the interpreter, whatever the fields say.
- `DC ZVA` decodes as `MSR_SYS` like cache maintenance, but it is a 64-byte zero store (`ZERO_BLOCK`): the interpreter writes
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
- FP helpers run with the guest's RMode and FZ in MXCSR (`HostFloat.hpp`), and their files build with `-frounding-math`.
  An instruction with its own rounding mode must not use `rint` or `nearbyint` (`round_to_even` is there for that).
  Under FZ the host compares and classifies a subnormal as zero, so test for one by its bits and flush an operand that
  an operation returns (`fp_flushed`). Check FP changes against QEMU in every RMode, with FZ clear and set.
- Half precision (`HalfFloat.hpp`) computes in double and rounds once more to half. Anything that changes a sign after an
  operation (FABD, FNMUL) does it on the rounded half: before it, the directed rounding modes swap.
- FP lanes use the shared ARM semantic helpers for NaNs, signed zero, rounding
  and saturation. Keep the reference implementation independent of native x86
  lowering; agreement between two copies of one bug is not a reference result.
