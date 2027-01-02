# FrostJIT

Read [the JIT guide](../../Docs/JIT.md) before implementation, debugging or review.
The [core rail](../../AGENTS.md) describes the core's layout and its host boundary.
Document a JIT change by updating the guide's section for that mechanism (no dated sections in the guide); put its dated
write-up, measurements and rejected attempts at the top of [the JIT history](../../Docs/archive/JIT-history.md).

One place per kind of fact, so a later change has one place to correct:

- The guide (`Docs/JIT.md`): how the mechanism works now, in a few lines a mechanism. Keep it short: an encoding, an old bug or a number belongs in the history or a comment.
- Bifrost's `Docs/Development/PROFILING.md`: the profiler, the waiting and stall reports, Tracy and the trace switches.
- The history: dated write-up, every number, rejected attempts, what was and was not tested.
- This file: contracts, what must not break and which test covers it. A number only where it is the reason for the rule.
- Bifrost's `Docs/Project/roadmap.md`: only what we plan to build, a plain line each. Open checks, known bugs, numbers and finished work go to the history.
- Bifrost's `Docs/Project/CHANGELOG.md`: 2 to 6 lines for people. The commit message carries the evidence.

A new history section can make an older "not measured" or "next section" line wrong: recheck them.

- `Compiler/BlockAnalysis.*` owns the interpreter-fallback question, leaf eligibility and the
  dead-NZCV scan (`nzcv_dead_prefix` for a successor snapshot, `nzcv_dead_in` for a loop);
  `BlockCompiler.cpp` runs the stages of one compilation in order: `BlockFormation.cpp` (which instructions the block holds),
  the optimizer, `BlockFrame.cpp`, `BlockPrologue.cpp` (entries, loop pins), `LeanPrescan.cpp`, the op loop, `BlockEpilogue.cpp`. What
  one stage leaves for a later one goes in `BlockBuild`, what an emitter reads is a member. `BlockFrame.cpp` must see the final IR
  after cache reset and before the prologue. Size the frame even with chain-skip and
  try scalar FP caching only if the vector cache stays inactive. `VerificationStores.cpp`
  records differential replay footprints. The translator alone decides what the interpreter steps:
  `instr_will_call_interp` translates the word into a scratch block and looks for `CALL_INTERP`. Never list instructions there. A form
  that no host can emit natively gets its `CALL_INTERP` in the translator, not a refusal in the emitter, which the question can't see.
- `FrostJIT` inherits its parts: a state struct per subject, each in a header beside the `.cpp` that works on it (the list is at the top of
  `Compiler/FrostJIT.hpp`). Put a new member in the part it belongs to; `FrostJIT.hpp` itself keeps the tables, their locks and method
  declarations. Two parts must not use the same member name. A part is destroyed after every member of `FrostJIT`, so it must not own
  anything that points into one (the pages of the edge slabs and the compilers stay members for that reason). `DispatchCaches` knows nothing of
  `FrostJIT` and must stay that way.
- `Compiler/FrostJIT.hpp` is private to `Source/FrostJIT/` (tests may include it). The emulator outside it uses
  `Runtime/Host/EmulatorBridge.hpp`: free functions forwarding to members, and `FrostJITPtr`, whose deleter is out of line so
  `Emulator.hpp`'s owners (`JitSet`, `GuestThread::jit`) can be destroyed without the class. The context-only bridge
  functions live in `Runtime/Host/FrostRuntime.cpp`, `jit_call_helper` in `Runtime/Dispatch/CallHelper.cpp`, the BIFROST_PROF sampler
  in `Runtime/Profiling/RuntimeSampler.cpp`, and Emulator-specific methods are Bifrost's (`Source/System/Core/Emulator/JitBridge.cpp` there). A new need is
  a new bridge function, not an include; the build fails if a non-JIT file uses a member without one.
- FrostJIT reaches its host only through `Runtime/Host/ExecutionContext.hpp`: guest memory, one interpreter step, syscalls
  (including the thunk path), signals, halt and cache invalidation, native libc, vDSO clocks, debugger polling, umask,
  ELF path and JIT renewal. Bifrost's `Emulator` implements it, and the standalone `frost::CPU`
  (`Source/FrostCPU/FrostCPU.cpp`) shares memory and translations across siblings and keeps exits per vCPU. Files in `Source/FrostJIT/` must
  not include `System/Core/Emulator.hpp` or call `Emulator` members directly; a new host need goes on the interface and
  both implementations. `Source/FrostCPU/` is excluded from Bifrost and `libbifrost.a`; `libfrostjit.a` compiles
  FrostJIT, the interpreter, Memory/CPU support and `Source/FrostCPU/`.
  `Include/FrostJIT/FrostCPU.hpp` and `frost_cpu.h` are the standalone public headers. The library's build, host-hook,
  Idunn and version contracts are in the [core rail](../../AGENTS.md).
- `make test-frost-run` (in `make check`, and Bifrost's `make verify`) runs every `Tests/Unit/jit_*.c` fixture on the core's own runner, so a new
  fixture runs there by default; its rules are in `Tests/FrostRun/AGENTS.md`.
- `Carry/` holds the profiles that decide what a hot block becomes ([Carry](../../Docs/JIT.md#lean-first-carry-when-hot), [regions](../../Docs/JIT.md#regions-experimental-off-by-default)).
  It holds `HotSide.cpp` (promotion, the exit profile and flip, quick start's counts, the choice of regions), `CarryProfile.hpp` (the profile and its
  limits), `HotLoop.hpp` (repeat and short-loop rules) and `LoopReport.cpp`. The loop report's `note_carry_block` and `dump_carry_candidates` read sampled hotness, each block's static
  chain targets and `carry_info_`, print the `[carry]` lines of the `BIFROST_PROF`/`BIFROST_PC_HIST` report and emit no code (`HotSide.cpp` does emit: the budget check and the trip stub). `carry_info_` is
  written under the compile lock or the exclusive table lock, so the reader takes `compile_mutex_` (try-lock, as `dump_memory_stats` does) and then the table lock.
  `carry_report` covers it.
- A mid-block exit (`BRCOND_ZERO`, `BRCOND_BIT` or `BRCOND` with `aux = 1`, `Compiler/SideExit.cpp`; a `BRCOND` after an `FP_CMP` is one only as an exit of a loop that stays one block, and then the compare leaves host flags, not raw ones) leaves through a tail emitted after the block from a captured layout: it
  must store every mapped guest register, not only the dirty ones (a loop pin is statically clean and ahead of memory), and the optimizer's
  branch barriers must stay (dead-store elimination clears at a branch). In ST code its chain slot lives in a stub `BlockEntry` under `side_exit_key`; anything
  that enumerates `blocks_` must tolerate those entries (no guest pc, `fn` null), and anything that retires a block must retire its `side_stubs_`.
  In MT code the slot is an edge of the block (`collect_edges` gives it the exit's layout). Such a block is `has_call` and unrecordable; `jit_side_exit` covers it.
- Carry's profile and flip (`Carry/HotSide.cpp`, `BIFROST_NO_CARRY_FOLLOW`): a block with exits Carry formed runs a 1,024-pass budget check at its
  common entry and counts each exit's taken tail; the trip stub leaves for the dispatcher before the block runs, so it may only sit where nothing is
  dirty (after the entry loads, before the pc store). A self-loop's back edge skips that entry, so it spends the same budget (`emit_selfloop_backedge`,
  after the flags are committed and before the slot or the MT poll) and leaves through the edge's own exit when it is spent; the next entry trips.
  Counting entries alone made a loop's usual way out look like its hot side. The decision lives per branch pc (`carry_follow_taken_`) and is shared
  by every block that holds the branch: `carry_trip` sets it from the exit's `flipped` bit (this translation's direction), never toggles it, since
  another block may have decided since this one compiled. `carry_trip` runs in a generated frame with no lock held, takes the table lock, and must keep
  `back_refs_[pc]` across `retire_blocks_locked` (the retire erases it, and a retranslation whose predecessors were forgotten is chained into by nobody;
  put the saved list back with `restore_back_refs`, which leaves out predecessors the same retire took).
  A flipped exit's continuation is the branch target, not `pc + 4`: anything that reasons about what runs after a mid-block exit (the NZCV-dead check
  in `SideExit.cpp`) asks `carry_continuation`. A flipped block is not contiguous: it takes the `has_inlined_leaf` path and records its ranges in
  `inlined_ranges_`, so nothing may assume `start_pc + count * 4` for it, and a loop exit that leaves the block early (the two-call limit) must first move `cur_pc` to the
  first untranslated instruction, because a non-contiguous block takes its next pc from it. The profile structs live until the JIT is released, because retired code still
  addresses them. `jit_carry_follow` covers it; its `loop` and `loop-mt` modes fail with a second flip if either the pass count or the set decision is undone.
- Quick start's branch counts (`quick_taken_`, `learn_quick_branches_locked`, `exits_foreseen` in `Carry/HotSide.cpp`): `carry_promote` fills
  `carry_bias_` and `carry_follow_taken_` before the block's first Carry translation. `BlockEntry::quick` says that a block has such counts; their word is the
  one of `fn`'s granule, so read it only under the table lock, while the entry stands. A block's own budget is already spent there. The counts take every pass through a block,
  not only those along the path, and other threads race for them, so they stay hints; a decision a profile made (`carry_toggles_`) is kept. The taken tail may
  change RFLAGS because NZCV is in `CPU` at every edge. A block with one exit nobody counted, and a repeat candidate, still get a profile.
  `jit_carry_follow` covers it (`Lean first`, `quick start off`).
- Carry through an unconditional jump (`BlockFormer::follow_jump`, `jump_tail_length` in `Compiler/Flags.cpp`, `-v` line `carry jumps followed`): a Carry
  block goes on at a `b`'s target when the path there ends (return, call, indirect branch, trap, backward conditional branch) within
  `kCarryJumpTail` (16) instructions and the block's room, holds no forward conditional branch, and branches back to neither the target (a loop
  head) nor the block's start. A copied forward branch would share its `carry_follow_taken_` decision with blocks that reach it another way (on
  bench_sort one copy's flip made the loop in another leave at every pass). The walk is a hint, like `selfloop_extent`; it counts a call as an end,
  which holds while chain-skip ends blocks at calls, and with `BIFROST_NO_CHAIN_SKIP=1` the block and the copy go on past it. Such a block is
  non-contiguous like a flipped one: each run it follows is an entry of `inlined_ranges_`, counted on the last entry, which holds because leaf
  inlining, the other writer, turns Carry formation off (`side_exits_allowed`); `block_holds` refuses code the block already holds. Past a call its exits can sit below its start, so `CarryProfile::branch_off` is
  signed and a profile is kept only when every offset fits 32 bits. Internal follows add no block start and no cycle inside the block, so every
  cycle still crosses a backward chain edge, where `jit_stop_pc` and the preemption poll sit. No follow into a registered native libc routine: its
  native entry exists only at a block start. `jit_carry_follow` covers it: `jump` and `jump-mt` (with `BIFROST_NO_CHAIN_SKIP=1` the flipped branch
  lies below the block's start).
- A promoted chain-skip path follows at most one BL, unless it is a region. `BlockFormer::translate_one` keeps the LR write, marks its
  `BRCOND_FALLTHRU` as `FollowedEdge::Call` and follows RET X30 only if `carry_preserves_lr` admitted every
  intervening IR op before optimization. Keep both branches as store barriers. Both targets start new
  `inlined_ranges_` entries. Nothing is tested at either edge: such code has no nested native callers (it needs chain-skip, where
  `BL_CALL` is off), and no path goes through a `jit_stop_pc`. One below `CPU::kStopPcLimit` names no code; one above is learned at the native
  entry (`keep_stop_apart`), which retires the blocks that hold it and keeps later paths off it. `jit_mt_publication`
  (`check_carry_call`, `check_stop_in_code`) covers stop PCs, changed return targets and invalidation. `jit_reg_pass` checks the PC and LR at a callee fault.
- Quick start (on by default, `BIFROST_QUICK_START=0` turns it off; `dbg().quick_start`, `Compiler/QuickStart.cpp`) must change nothing while it is off:
  no stubs, no budget table, no longer mapping. Every result is in `CPU` wherever the block can be left, because a fault exit carries only the
  instruction's index. `find_dead_stores` leaves out a store only when the register is overwritten first; `claim` stores such a value if it needs its host register; a load or an `LDP` writes no register before all of its accesses are done. NZCV stays out of memory only where a later instruction
  sets it with no access or exit in between (`find_dead_stores`). A reader then takes it from RFLAGS, so
  the instructions listed there as leaving RFLAGS alone must do so; scalar floating point can exit (`leave_on_nan`), so it counts as an access. A new instruction needs its case in `covers()` and in `emit()`, and one that reads
  NZCV or touches memory also in `find_dead_stores()`. One that can't leave the block and writes only Rd can go with the ones that leave out a store there. `run()` reserves 8 KiB for the largest block: raise it with the length limit. No block may be
  shorter than `kQuickGranule`, or two would share a budget. `test_jit_quick_start.sh` runs fixtures as new code only, promoted early and as usual;
  after a change here run `sequence_fuzz.py` (with and without `--programs`) with the switch on too.
- Regions (`BIFROST_REGIONS=1`, off by default; `dbg().regions`) must change nothing while they are off: `regions_allowed()` guards what forms them and what a
  profile learns for them, and the exits' constants (`plan_carry_writes`), `carry_bias_` and load forwarding beside an ATOMIC (`optimize_ir`) ask the switch
  themselves. To check a change, compare `code-shape` in `-v` between builds with regions off (`BIFROST_NO_ASLR=1`). What they rest on:
  - `carry_trip` turns a block that ran `region_after` entries into a region (`carry_regions_`) unless it ends at an indirect branch without a usual target,
    or at one that fewer than `kRegionMinReach` of the entries reach (`tail_reached`). Such a block is marked `kCarryNoRegion` in `carry_rounds_`, or it would
    count and be retranslated again and again. Only the passes that reach the branch vote on its target, since every block that holds the branch uses the answer.
    `carry_targets_` and `carry_bias_` are hints that other threads race for; formation must stay correct with any value in them.
  - Counting is the dear part (a vote at each pass, and a translation to end it), so `carry_trip` turns blocks away before it, when the last round of their
    exit profile ends: `kCarryNoRegion` if fewer than `kRegionMinArrival` of the passes ran to the end, and no usual target for `tail_pc` if the vote of
    that round is clear. It never records a usual target there. `stays_likely` ends a region at every backward branch, since the fall-through is a loop's
    way out. `jit_region_vote` (`even`, `back`) covers the first and the last.
  - Most regions need no count: quick start's blocks vote too (`quick_votes_`, only mapped with regions on), `learn_quick_branches_locked` follows the path through calls and returns, and
    `region_foreseen` makes `translate_block` start again as a region (`region_now_`) right after formation, while nothing is emitted. `carry_bias_` then also holds
    backward branches.
  - A followed `ReturnOut` drops its pair (`emit_ring_drop`) without a host `ret`, so the CPU's return predictor stays one entry ahead for good and later host
    returns miss: a threaded parser had 19 million misses for 0.1 million and lost 12% where it now gains 4%. With the ring in use, `expected_target` follows one only if
    `returns_into_loop` walks back to the return address with 99% of the passes. "The path has a backward branch" is not enough: shared tails are
    reached by one too. Look at `ex_ret_near_ret_mispred` after a change to calls or returns. `jit_region_vote` (`out`, `out-mt`) covers it.
  - `followed_calls_open_` and `carry_exits_` are read back in the order they were formed (`take_open_call`, `take_carry_exit`), because a region can hold a
    branch twice: nothing may reorder or drop a followed edge or an exit between formation and emission.
  - `ir_block.return_pc` and `ends_in_ret` describe the block's end: clear both where a BLR or RET is followed, or the epilogue pushes a wrong pair.
  - A `BR_EXPECT` commits NZCV before its compare, and its exit reads the target from the captured layout.
  - `block_holds` asks only about the function the path is in, so a function can be in a region twice, but never inside itself (`can_call`).
  `test_jit_regions.sh` runs the fixtures with low thresholds (`BIFROST_CARRY_AFTER=32 BIFROST_REGION_AFTER=128`); run the `jit_` tests and `sequence_fuzz.py
  --programs` the same way after a change here.
- A block ends at an ISB (`BlockFormer::run`), with an edge that a rewrite revokes: past it the program may expect code that another thread wrote.
- A short loop's second copy (`BlockFormer::copy_loop_body`, rules and numbers in `Carry/HotLoop.hpp`): MT only, conditional back edge, integer ops
  only, no other way back and no exit Carry formed. The first copy's branch becomes a flipped exit (`leave_where_not_taken`); the second stays the block's
  back edge. `loop_lengths_` holds what is known per pc: `emit_selfloop_exit` counts the ticks that stop the loop (`loop_ticks_`, on the cold exit, never
  per pass), `count_loop` then asks for a translation with a `kLoopLengthProfile`, and `decide_loop_copy` picks. Do not copy without that measurement: a
  loop of a few passes gets slower (mispredicted exits). Both copies come from the same words, so `make_block_entry` files the block as one contiguous
  range of `loop_copied_` instructions; as two ranges every `mprotect` over it would retire it. `BlockEntry::instr_count` is that range, not the copies.
  `jit_loop_copy`, `jit_mt_publication` and `sequence_fuzz.py --programs` with `BIFROST_LOOP_COPY_AFTER=0` cover it.
- Lean first, Carry when hot (`BIFROST_CARRY_AFTER`, `carry_promote` in `Carry/HotSide.cpp`): a Lean block that Carry would translate differently gets a
  budget (never a `CarryProfile`: a JIT holds ~700k blocks) through the same check and trip stub, so it has a budget or
  an exit profile, never both. The budget is the word of its check's granule in `quick_budgets_` and the trip a call of quick start's tail (`emit_near_trip`): from the
  check to its end such a block must take `kQuickGranule` bytes, or two share a word. Without quick start or the shared entry it is one `int32_t` in `lean_budgets_`.
  `carry_promote` takes the spent budget with an exchange before the table lock, so entries that race it leave without
  queueing on the lock, then adds the pc to `carry_hot_` and retires the block like `carry_trip` (`retire_for_retranslation_locked` keeps
  `back_refs_[pc]`). A hot block compiles with `merge_known`: splitting at known starts there stops at the Lean blocks around it and gave CoreMark +3.5%
  cycles. Recording and verification never count. For every disk hit whose first relocation is the window load, `install_cached`
  places the ordinary check between that load and the body: both entries count (5,120 by default on disk hits). Do not take Memory's code-origin lock while holding the JIT table lock.
  Preserve the straight-line cold prefix or change
  its admission check; in particular do not splice into a deferred PC-store stub. Hot PCs bypass the disk lookup. `rp_pred_layouts` leaves out a predecessor slot whose block has not been given
  Carry (`carry_hot_starts_` says no; a side-exit stub key maps to its block): counted as a slot that holds nothing, it left a block promoted before
  its predecessors with no register entry. `jit_carry_follow` and `jit_reg_pass` (last run of each) cover it.
- An eager `STORE_REG` stores a constant as an immediate when it fits, no register holds it and nothing reads it later. Do not
  defer stores into RAX/RCX/RDX/R8 for a block that is not a loop to save the eager store: it was tried and added instructions (a spill at each clobber).
  Carry is on by default; only `BIFROST_CARRY=0` turns it off, so a test that needs Lean's blocks must set that, not unset the variable, and a test
  that needs Carry on a block's first translation sets `BIFROST_CARRY_AFTER=0`.
  A recording compile never forms Carry, as such blocks are unrecordable; the guest's own compile of the same block does.
- Register passing (`BIFROST_CARRY`, `Compiler/RegisterPassing.cpp`; off with `BIFROST_NO_REG_PASS`): a chain edge may enter its target past the loads
  of the guest registers the predecessor already holds. The predecessor's copies are clean arch-vreg mappings (`vreg_home_[a]` clean, equal to
  `cpu.regs[a]`) in `RP_HOSTS` (never RAX, which carries the next pc, or R11, the scratch of an MT exit); `rp_release` makes one when a temporary
  that still holds a guest register's value dies, and `rp_capture_layout` records them where a slot is emitted (the block's fall-through slot,
  `emit_taken_path_epilogue` for the taken slot and for each deferred mid-block exit, which swaps in the state captured at its branch; the
  emitter that writes `rp_taken_layout_` for an exit tail must not leave it set for the block's own taken slot, `flush_deferred_side_exits` restores it).
  The successor's register entry follows its entry loads (`rp_emit_entry_loads`) and is published in `RegPass` (`reg_pass_`, indexed by
  `BlockEntry::reg_pass`, with the layouts), never in `BlockEntry` itself. A slot is patched to the register entry only through
  `chain_target_for`, which requires the slot's layout to cover the entry layout exactly (guest register and host register), at every patch
  site (`try_chain_block`, `chain_back_references`, `refresh_mt_edges`). A copy must stay equal to memory: anything that writes a guest register's
  memory without going through `STORE_REG`, `store_reg_to_vreg`, `set_vreg_reg` or `alloc_reg_for` on that register, or that may change one behind
  the allocator (calls, SVC, `invalidate_all_vregs`), must call `rp_unbind`/`rp_unbind_all`.
  A pinned loop may publish a separate full-match entry after the loads of its advertised pins. Derive its layout
  from `arch_pin_` and `RP_HOSTS` only. Never give it ordinary mirrors or partial stubs. Skip no earlier prologue
  work. Both entries must load the remaining pins (especially R11) and run the MT stop check. Only a repeat
  jumps past those loads and the check. `jit_reg_pass` exercises this path without `-v` (statistics force plain entry).
  A short, promoted scalar Carry loop in MT can pass clean copies from its **normal side exits only** (`rp_carry_side_layout`). Commit dirty
  registers and pins once from that branch's snapshot, then capture the survivors after packing flags. The MT slot must not clobber any
  advertised host register; a stopped, empty, or revoked link still observes complete canonical state. The fault and repeat paths don't use
  the side layout. Recording, `BIFROST_JIT_VERIFY` and native libc entry paths have no copies or register entry. The block trace stays in
  front of an entry that would skip it. Everything after the entry loads (the pc store of a block that calls out, the statistics
  count, the vector loads) runs on both entries. A partial-entry stub (`rp_emit_stubs`, compile time only: patch sites do not emit code) loads
  entry registers from memory and jumps to the register entry, so the entry layout must list every register the block's exit layout may carry
  that the block did not map itself. A register loaded only to be handed on (`BIFROST_REG_PASS_THROUGH=1`) must be one the block never touches
  and a block that calls out gets none, because the call drops every copy. Verifying a change: a temporary compare of each layout entry with `cpu.regs[]` before every
  slot (a `cmp reg, [rbx+disp]; je; ud2` per entry, not kept) over the JIT tests and CoreMark found a layout recorded for the wrong slot.
  `jit_reg_pass` covers it.
- In eligible non-loop Carry blocks, `plan_carry_writes` runs after the use scan and before the kill lists.
  A fault alone can observe an intermediate write. A temporary CSEL result is safe to cross only after
  checking both inputs for architectural reads. This does not extend the LR proof. A skipped STORE_REG
  must clear the old guest mapping without binding a clean copy. Its source is live through the last observer,
  including a use added solely for recovery. Side exits and deferred faults use the captured op index and allocator
  layout, before NZCV recovery or any clobber. A scalar access declined by `compile_guarded_mem` commits inline.
  A followed BL/RET is no recovery point, since nothing leaves there; a `BR_EXPECT` is one. A terminal branch or host
  call still ends the path. Only nonexclusive LDAR uses the scalar guard contract. Its inline
  fallback publishes pending writes first. A memory barrier reads no GPR and stays in place.
  Keep immediate stores eager because rematerialized values may have no stack contents. In a region the exits write such a
  constant from `CarryWrite::value` instead (`jit_late_registers`), and `x30_stored_as` must not count on it being in memory. The dirty value never
  crosses a published chain slot. `jit_reg_pass` checks the branch, overwrite and fault.
- Exit fix-ups (`rp_fixup_exit`, plan in `Compiler/RegisterPassingPlan.hpp`): a slot to a static successor already translated with a register
  entry (the targets `rp_prepare_hints` looked up) first moves the entry registers it holds in other hosts and loads the ones it lacks, so its
  layout covers the entry. The steps go in front of the slot offset and touch only `RP_HOSTS`; the allocator's state is not changed (the taken path
  is emitted while the fall-through is still being compiled), so the plan derives the slot's layout from the captured one. Applied only when an
  entry register is in place or movable. A copy is forgotten when its host is overwritten only if that guest still lives there: clearing it after
  the guest moved on claimed a garbage host on a register exchange and miscompiled ART. `register_passing_plan` (host, in `make verify`) simulates
  the steps; a temporary `cmp host, [cpu.regs]; je; ud2` per claimed copy after the fix-ups (not kept) is how that bug was found.
- `IR/` owns typed instructions, translation, optimization and validation.
  Factories/readers are the parameter contract.
- `IR/Ops.def` has one row per op and makes the `IROp` enum, the names and the `OpInfo` table (`IR/OpInfo.hpp`): what `dest`,
  `src1` and `src2` hold (a value, a guest register number, a vector register number), what the op does to NZCV, its kind and its traits. The
  passes and planners ask it. Do not add another switch that lists which ops write a register, fault, read NZCV or are plain integer
  code; a local list is only for what one emitter can do. X5, V5 and vreg 5 are all the number 5, so ask `dest_operand()`,
  `src1_operand()` or `src2_operand()` before using a field as a vreg. A trait is a promise its readers rely on: before giving
  an op `kInline`, read them (`nzcv_lazy_safe_op`, `carry_preserves_lr`, `rp_select_entry`, `scan_covered_guards`,
  `loop_allows_extra_pins`, `hot_carry_loop`, `sink_flag_setters`, the deferred pc store). Rows that contradict themselves do not compile, and
  `BIFROST_IR_VALIDATE=1` reports a field that can't hold what its row says.
- `CodeGen/` owns operation emission; `Backend/` owns host instruction encoding;
  `RegisterAlloc/` owns scalar mappings and spills; `Runtime/` owns `Dispatch/`, translated code
  in memory (`CodeCache/`) and on disk (`DiskCache/`), `Profiling/`, and `Host/`: what FrostJIT and its host ask of each other, with
  fault recovery and forks. Put a new file in one of the five. Sparse host-side tables (fault sites,
  `PcFilter` bits) call `host_pages_no_huge()` (`System/Core/HostPagePolicy.hpp`)
  right after mapping. The code buffer calls `host_pages_huge()`, which matters on a host set to THP `madvise`; guest storage keeps
  the host's setting.
- JIT lifetime across fork/exec: a fork child keeps the parent's JIT and translations (a Zygote child
  starts warm). `fork_guest` takes every live instance's locks with its own, all or none
  (`FrostJIT::try_lock_for_fork`), and the child re-creates them and restarts the preemption ticker
  (`reset_after_fork_child`, `Runtime/Host/Fork.cpp`); the private code buffer gives each process its own
  copy. A new JIT lock that a translation, publication or invalidation holds goes into that set. `frost::CPU::before_fork` does the
  same for the standalone library, with its `execution` lock and guest memory's. `BIFROST_PERF_MAP` notes
  its map's length there (every publication holds `blocks_mutex_`) and the child copies that prefix into its own map. `BIFROST_REGALLOC_PROFILE` reopens its file in a child under the child's `%p`. When
  the locks cannot be taken, or per-thread JITs exist, the child runs interpreted as before. `execve`
  gives the new image a fresh JIT (`Emulator::restart_jit_for_exec`, which abandons the old one because
  the caller is still returning through its code buffer). Anything process-wide a JIT starts must be
  re-startable in a fork child. `test_fork_jit`, `test_exec_jit.sh` and `test_exec_mt` cover it.
- JIT switches are `CoreDebugFlags` members (`Source/System/Core/CoreDebugFlags.hpp`, read through `dbg()`), parsed once
  from the environment with the variable's name quoted in the parser: `frostjit.mk` lists the quoted names of that header and
  `FROST_SWITCH_HEADERS` (Bifrost's `DebugFlags.hpp`) into the disk-cache fingerprint
  (`JitCodegenSwitches.inc`), so a switch must not be read with `getenv` in the JIT or set with `setenv` at run time.
  The exceptions are `PersistentCache` (its settings arrive from `Main`'s options through the environment) and
  `FrostJIT::force_rwx_code_buffers` for shared-JIT mode.
- Preserve aliases and precise fault state. Spill/drop mappings before
  overwriting a live host register. Taken-path emission must not consume dirty
  state needed while emitting the fall-through path. Keep bounds, permissions
  and userfaultfd guards intact.
- Keep generated decode/signature tables in `Include/Generated/` synchronized
  through `Tools/CodeGen/`, never manual generated-header edits. Native SIMD
  helper encodings live in `native_simd.txt`. After changing it or a helper,
  run `make nativegen-expect` (QEMU) and commit the spec, generated header,
  generated test and expectations together. Inline bodies in
  `CodeGen/Native/NativeSIMDInline.cpp` must match their `run<K>` lane for
  lane, and `native_simd_inlinable` must accept exactly what the emitter
  emits. The JIT inlines most
  kinds, so the generated guest fixture rarely reaches a `run<K>` body: the helper
  host test (`make test-native-simd-helpers`, part of `make verify`) runs every
  body against the same QEMU hashes. `vec_inst_operands` lists each kind's
  vector reads and writes by hand; add a new kind there (a kind that accumulates
  into Vd reads it, and a halfword element by index names Vm in four bits only).
  A row takes precedence over `simd_dp.txt`, so it must not cover a word that table
  already lowers. The generator pins Vd, Vn, Vm and Va to V2, V0, V1 and V2: it never runs an
  odd halfword element index, a high Vm or an aliased register, which
  `sequence_fuzz.py` does when its pool is given those words.
- `vector_only_simd` covers audited native bodies that access only vectors and FP state. Before extending
  it, check the helper for guest GPR reads, memory accesses and exits. The pre-scan and emitter must agree
  on the caller-saved mask. Keep the window save and restore and the full XMM call boundary. The INS
  helper (hosts without SSE4.1) reads a guest GPR and must still flush. Test `jit_fp_frint_current` and `jit_native_simd_gen` with AVX2 off too.
- A body that uses YMM (`emit_vex3` with `l256`) stays in YMM0-2, runs `vzeroupper` before any legacy-encoded SSE (the rest of the
  code buffer is legacy SSE) and needs `has_avx2()`. A body that borrows XMM3 or higher
  must be refused by `native_simd_cache_compatible`: the byte and halfword `SatRoundShift` and the `.8h` half-precision forms use YMM, and the
  `.16b` `SatRoundShift` needs XMM3. `jit_native_simd_gen` covers each form; aliasing and exhaustive lane values were checked with a throwaway QEMU
  comparison (see the history).
- A block that starts a registered guest `memcpy`/`memmove`/`memset` or `inflate` (`NativeLibcRoutines`, `Emulator::native_libc()`)
  begins with `emit_native_libc_entry`, emitted at the chain entry before anything is cached. Only the memory routines get the size
  check on `x2` (`native_libc_takes_size`). `inflate` may call the guest's allocator from the helper. The entry leaves by the dynamic
  `CALL_INTERP` exit, so it must stay where no register, flag or vector state is live, and `jit_native_libc` must leave `cpu.pc`
  at the routine's own entry when it declines. Keep it out of verify and slow-store compiles; a block
  compiled with it must not be reusable from the disk cache (`record_block` refuses such a pc).
- Bionic's mutex functions (`emit_native_mutex_entry`, `CodeGen/Native/NativeMutex.cpp`) start at the same place under the same rules, but leave through
  the return ring and the indirect-branch probe like a RET. It may only do what the guest's code would do for a free mutex: every way out before the swap
  leaves the mutex alone, a failed swap in an unlock puts the owner back, and a mutex across two pages or not aligned to 4 is the guest's. Its fault
  sites lead to the guest's code, which makes the access again and faults at its own pc, so a new access there needs a site too. The layout it assumes is
  checked by the host, not here (`NativeLibcRoutines`, `kMutexBuilds` in Bifrost's `NativeLibc.cpp`).
- Bionic's `sincosf` (`emit_native_sincosf_entry`, `CodeGen/Native/NativeSinCos.cpp`) starts and leaves like the mutex entries (`emit_native_return`,
  `emit_forget_native_fault`). Its results must have the bits of the guest's code, so never reorder, fuse or split an operation there, and use neither the
  host's libm nor this entry for `sinf` and `cosf`: Bionic's compiler left their last step unfused. Its check compares every angle
  (`ALL=1 Scripts/Android/test_android_native_sincosf.sh` in Bifrost).
- A Lean access may skip its gate compare only when `scan_covered_guards` proves an earlier access of the block used the same
  base value and offset at a width no smaller, with only straight-line scalar ops between and no `BRCOND_SKIP` in the block;
  `guard_checked_` records that the earlier access really emitted its compare. A covered access is still a registered fault site
  with its fault exit (`DeferredGuard::covered` drops only the compare and the page checks); an acquire load is never covered.
  Add an op to the scan's list only if it cannot branch, call, fault or write the base. `jit_guard_stubs` has the pair cases.
  Under data TBI a covered access also takes its cover's untagged address (`effective` + `DeferredGuard::disp`) instead of
  untagging again, but only when the cover is the last deferred guard and nothing was emitted since it ended (`DeferredGuard::end`,
  0 when the access wrote `effective`): its cold paths keep `effective` or strip its tag in place, so code emitted in between (a flag pack, a reload) must
  end the reuse. `jit_guard_stubs` (tagged pairs, `reverse_list`) covers it; a wrong reused address crashes the fixture.
- Unguarded mode (`access_unguarded`, `CodeGen/Integer/Memory.cpp`): in the shared JIT every plain scalar, pair, Q and lane access is compiled as
  covered, outside verification and store tracing. It needs a guest without data TBI or with `lazy_tags`, and either no userfaultfd yet or
  `Memory::host_covers_missing()`. It relies on three things: guest pages fault through host protection, registered missing pages through the host's
  userfaultfd, and `redirect_memory_fault` takes a SIGSEGV at a registered site whatever its address (the interpreter replays the
  access; SIGBUS keeps the window test, as it trusts the address). A SIGBUS on anonymous memory is replayed as well, never raised directly: the
  page may be filled by then. When the host cannot cover missing pages, the syscall that finds out calls `Emulator::require_jit_guards`, which renews
  the JIT (or invalidates it all when a retired instance still waits); code still running in a thread until its next dispatch boundary is the
  remaining window, which no test covers. A new path that reads the gate or software checks must not assume unguarded code checked.
- A tagged address faults in unguarded code every time, so `jit_fault_step` gives that access its gate back (`keep_access_gate`: its pc goes into
  `tagged_accesses_` and its blocks are retired). Without it Scudo's tagged chunk headers took 1.8 million faults in one Android container test, with
  it 8. `PcFilter` never forgets and may answer yes for another pc, which only costs a compare. A fresh JIT instance learns them again.
- An address within `Memory::WINDOW_GUARD_GAP` below 2^64 wraps into the `PROT_NONE` gap below the window and faults; the
  header page sits under that gap, so nothing may be mapped in it. `jit_wild_pointer` covers wild addresses, `jit_window_bounds` (entry
  `window_bounds`, which `--filter jit` misses) the wrap into the gap, `test_userfaultfd` and `userfaultfd_threads` missing pages. Where the host
  covers missing pages those fixtures' plain accesses stay unguarded with a userfaultfd open: `make verify` is what runs them with the gate.
- A PC has no tag and is a multiple of 4. Generated code passes the target of an indirect branch on as it is; `run_block` corrects it where no
  block is found (the tag goes, a misaligned PC is stepped so that `fetch_inst` raises SIGBUS). So never file a block, an edge or a cache entry
  under a PC that didn't come through there. The interpreter drops the tag at the branch. `jit_wild_pointer` covers both.
- The disk cache's per-block record is `NativeBody`, packed by `pack_body` and read by `unpack_body` (`CacheRecording.cpp`); bump the
  format version in `PersistentCache.cpp` (and `test_jit_disk_cache.sh`) when it or a recorded slot's encoding changes.
- `load_ahead` (`CacheRecording.cpp`) installs records nobody has asked for yet, after the block that was asked for is in the table. Each goes through
  the same checks and publication as any other (`load_ahead_shared`: raced or invalidated ones are dropped, and end the group). It must not make a
  full code cache recycle, read guest code other than through `read_mapped_code` (the file may have shrunk), or load a pc the program has been at
  (`block_starts_`, `carry_hot_starts_`). In `-v`, `ahead` counts them; they are part of `hits`. `jit_disk_cache` covers it
  (`jit_disk_cache_order.c`).
- A pair (`LDP`/`STP`/`LDPSW`) uses the native guarded path. Its translation must
  complete every load before writing any architectural register (and write the base
  last), and a store pair must write none: a fault on the second half restarts the
  whole instruction. `jit_host_fault` checks this, including `ldp x13, x12, [x13]`.
- The exclusive monitor is `System/Core/ExclusiveMonitor.hpp` (a fork child resets its held bits); the interpreter, the
  `jit_ldxr/stxr/stlr` helpers and `CodeGen/Integer/Atomics.cpp` implement one
  protocol and must change together: version read before the value at LDXR; STXR/STLR
  hold the bucket across check and write and bump on a write. The native STXR takes it only unlocked at the LDXR's
  version (one `lock cmpxchg`) and fails when another CPU holds it; never make it wait there. Never bump before the
  write without the lock (that loses ABA protection under real parallelism; only
  `jit_llsc_native`'s four-CPU LIFO shows it). The access is a registered fault site
  whose stub releases the bucket first. `CLEAR_EXCLUSIVE` implements CLREX. STLR's unlock is a locked instruction, since a
  later LDAR may not pass the store (`jit_memory_order`); taking the bucket orders only what comes before.
- LDXP/STXP of W registers are `LDXR_FAST`/`STXR_FAST` of width 8, of X registers width 16: `LOAD_PAIR_HI` must directly follow
  the load and `STORE_PAIR_HI` directly precede the store, since the upper word passes through `excl_value_hi`/`excl_store_hi`.
  The native store holds the CPU pointer in RSI while `cmpxchg16b` uses RBX. Nothing between the two moves may use `CPU_REG`,
  and the fault stub restores it before anything else. `jit_llsc_native` covers pairs.
- `translate_exclusive_loop` turns an LDXR/STXR/CBNZ loop that sets bits, adds, subtracts or swaps (LDAXR and STLXR too) into one `ATOMIC`
  (`kAtomExclusive*`). Keep four things: its write is a locked instruction (a later LDAR may not pass an STLXR), it writes and
  bumps the bucket even when the bits are set (a skipped or unbumped write loses the order a `DMB ST` before it gives, which
  `jit_memory_order` checks), its guard never takes the software-checks bypass, and it clears the
  reservation. A fault steps the LDXR alone, so the STXR faults at its own pc. `jit_llsc_native` and `jit_memory_order` cover it. BIC,
  EOR, `subs`, compare-and-swap and byte loops still run as pairs.
- NZCV out of memory (`nzcv_lazy_`, `Compiler/Flags.cpp`): `clobber_flags` skips the pack when the block's next ADDS/SUBS/TST comes first and only
  `nzcv_lazy_safe_op` ops sit between (dead, or recomputed by the fault exits of the guarded accesses there from the setter's guest registers or
  constants, which nothing may write before the last of them). It runs only while an op of `cur_insts_` compiles (`nzcv_scan_ok_`), never in the
  epilogue. The recipe travels in `GuardState`, so a deferred tail sees the one of its access; `emit_memory_fault_exit` commits the registers and then
  recomputes. Anything else compiled while a recipe is pending (and the unguarded LOAD_MEM/STORE_MEM fallback, whose helper can raise a guest fault)
  calls `resolve_nzcv_lazy` first. It takes the `kInline` ops that keep NZCV: none of them may exit, call out, read NZCV or fault except through
  `emit_memory_fault_exit`. `jit_nzcv_fault` covers every setter form; removing the recompute fails it.
- A B.EQ or B.NE can settle all of NZCV (`known_nzcv`, `Compiler/Flags.cpp`): on the side where the result is zero after SUBS or TST, and on the other after a
  TST whose constant mask leaves out the sign. NZCV is then stored as a constant, which keeps RAX and RFLAGS, or is the recipe of a fault exit (kind 3). An ADDS
  that gives zero settles nothing (C and V depend on the operands). The search goes back to the nearest op that writes NZCV and stops at calls and `BRCOND_SKIP`,
  so an emitter must not pack flags that its own op has just set. The `SETTLED` and `TAKEN` cases of `jit_nzcv_fault` cover both sides.
- `sink_flag_setters` (IR/Passes/Optimize.cpp, after `optimize_ir`, never with BRCOND_SKIP) moves a compare or test down to the access, branch or
  select that ends a run of plain integer ops, which would overwrite RFLAGS. It never crosses an access, so a fault still sees the setter's
  NZCV (`jit_nzcv_fault`).
- A loop that starts with an access keeps its flags out of memory too (`plan_loop_nzcv`, LeanPrescan.cpp): the fault exits in front of the first
  setter recompute them, unless a pinned register that every pass moves by a constant still equals its copy in `cpu.regs[]` (the first pass:
  memory holds the entry's flags). So nothing in such a loop may write that pin back or leave without the flags; `emit_selfloop_exit` stores
  them. Loops without such a register, or being recorded for the disk cache, store them every pass. `jit_nzcv_fault` faults on
  the first and later passes and stops a loop with a timer.
- Code behind a loop's last setter that overwrites RFLAGS (vector code, a gate compare) leaves NZCV out of memory as well, and the loop's branch compares again
  (`late_nzcv_`, `emit_late_flags`). `plan_loop_nzcv` has to prove the way from the setter to the branch: integer code, guarded accesses and `nzcv_window_vector`
  ops, no exit, and no write to the compare's inputs. What can leave the block on the way stores NZCV first: a fault exit, and `emit_pending_nzcv` in front of an
  interpreter step (`emit_fp_interp_step`, `emit_call_interp`). A new way for vector code to leave needs that call too; the replay of a float run can't leave.
  A step also writes the pins to `cpu.regs[]`, so at the next head the moving register can equal its copy: memory must have the last setter's flags by then, which
  is why such a loop may have only one setter. `test a, a` stands for an in-place SUBS only in front of a B.NE back to the head. `jit_nzcv_fault` (`FLOAT_FAULT`,
  `tick_float`) covers it; only FMAX, FMIN and their kind take the step for an ordinary NaN, so a case for the step has to use one of them.
- An unguarded access keeps RFLAGS for the select or branch after it (`flags_wanted_after_access`), also one that moves its pointer, whose ADD is
  then a LEA, and one of a Q register (`flag_neutral_vector_access`), which is emitted as a plain MOVUPD. So nothing that `compile_guarded_vector` emits for
  an unguarded access may write RFLAGS. A Q access keeps them only with a recipe for its fault exit; a scalar one stores NZCV first if it has none.
- CSEL only needs RAX to reload NZCV. With direct carry, HI/LS must restore CF after SETcc or CMOVcc.
  Only keep flags across a flag-neutral unguarded access after publishing them for the fault handler, or with a recipe
  (`nzcv_recipe`) from which its fault exit recomputes them.
  Test both paths with `jit_csel` and `jit_nzcv_fault`.
- `flags_match_pstate_` (host flags already published or loaded by a BRCOND, unchanged since) lets exits and
  `clobber_flags` skip the store; every flag setter must clear it, and only public
  Lean compiles use it (`host_flags_match_pstate()`). NZCV lives in `CPU::nzcv_host` as the
  `lahf; seto al` image (N bit 15, Z bit 14, bit 8 = x86 CF = NOT ARM C, V bit 0):
  `emit_materialize_flags` adds a `cmc` for ADD-convention producers, stores all of EAX (a narrower
  store than a reader's load misses store forwarding) and clobbers RAX only, and
  `emit_load_flags_from_pstate` (`add al, 0x7f; sahf`) clobbers RAX only. A constant NZCV goes
  through `host_from_arm_nzcv`; C++ uses `nzcv()`/`set_nzcv()`, never the raw bits. BRCOND, its side exit,
  CCMP, CSET, CSEL and FCSEL share `stored_flag_mask` for single flags and HI/LS. HI tests both
  stored CF and ZF clear. LS tests either set. The mask is zero for live host flags.
  The direct CSET clears its destination before TEST. Other forms zero-extend after SETcc.
  `clobber_flags(dead, true)` keeps every mapping. Use it only when the caller uses no
  untracked fixed scratch: the NZCV pack saves RAX only if mapped or holding the next PC.
  Other callers still flush RAX/RCX/RDX and save RAX, which may hold an untracked value.
- `IMM` emits nothing, it only records the constant in `jit_consts_`. The op that reads it decides: an x86 immediate, the CSET form of CSEL
  (constants 0 and 1, read through `csel_const`), or a register, which `ensure_vreg`, `load_vreg_to_reg` and the `force_` pair load on the spot. Do not
  predict that choice in a pre-scan, and never read a scratch operand's home or stack slot without one of those. `ensure_vreg` gives the constant the
  register its own hint names (`rp_pref_`) and leaves the op's hint for the op's result: without that, SHA-512 took 1.5% more cycles. Pass 1.6
  gives equal long constants one vreg. Keep it to values no x86 immediate can hold: the immediate forms need the constant's last use. It stays out of
  blocks with a `BRCOND_SKIP`, where the first reader's load can be jumped over (`jit_shared_constants`). Pass 0b of
  `optimize_ir` relies on `LOAD_MEM` and the shared 32-bit `ADDS/SUBS` emitter zero-extending.
- Scalar FMAX/FMIN/FMAXNM/FMINNM (`FP_BINOP` 4-7) take the cold step for NaN inputs only. Equal operands are exact
  inline: the operation in both operand orders, ANDed for max and ORed for min (x86 returns the second operand on a tie,
  Arm orders +0 above -0). Do not test the result for zero: `max(x, 0)` is zero for every negative input, and each such
  result was an interpreter step (about 800 host instructions). `jit_fp_scalar_fminmax` covers every special pair.
- Scalar FMUL/FMULX/FMLA/FMLS by element are `FP_BINOP`/`FMADD`/`FMSUB` with a source element
  (`lane`, IR `cond` = element + 1); `fp_decode::scalar_fp_by_element` decides for the translator
  and `BlockAnalysis` alike. The element comes from `fp_load_lane`: under the low-half FP cache an
  upper-half element is read from memory, never from the XMM.
- A native inline integer body takes its VEX path only when every operand is held by the vector cache (`held` in
  `emit_native_simd_inline`, never under the low-half FP cache): XMM0-1 are its only scratch and Vd is written after every
  source is read. The generated fixture pins V0-V2, so a change there also needs a differential over aliased and high registers.
- FRECPS, FRSQRTS, FRECPE and FRSQRTE `.2s`/`.4s` are native for ordinary lanes; the rest, and `.2d`, take the `Reciprocal` helper, which follows
  FPCR and sets the FPSR exception bits exactly. A plain `vfnmadd` gives the right numbers and loses IXC, so the steps run natively only
  once FPSR.IXC is set (it accumulates) and FPCR.FZ is clear (IDC). The cold step of the kinds in `steps_in_helper` calls the helper, not the interpreter
  (`emit_fp_interp_step`): zeros and infinities are ordinary input here. `jit_simd_recip` compares both with QEMU, with FPSR clear and
  with IXC set; only the second reaches the native steps. `sequence_fuzz.py` ignores the exception bits unless given `--ignore-fpsr 0`.
- Half precision (`HalfSIMDInline.cpp`, needs AVX2, FMA3 and F16C) computes in single. `half_plan` says what a word computes and which
  vectors it reads, for the emitter and the vector cache alike. XMM1 collects the lanes for the helper: NaN, FPCR.FZ16 set, and in a
  multiply-add a single result on the midpoint of two halves (about 1 in 1000 lanes), where a second rounding could go wrong. A scalar's
  unused lanes are 0, but 0 - 0 can leave -0 in them, so they are cleared after narrowing. `jit_fp16` covers this with random numbers.
- Vector FMLA/FMLS by element are `SIMD_FP_FMA` with a lane (`fp_decode::vector_fp_fma_by_element`,
  checked before the native SIMD table). Single-register LD1R is `LOAD_MEM` + `SIMD_DUP`.
- `fixed_effects` in `CodeGen/FloatSIMD/SIMD/Dispatch.cpp` describes straight-line bodies with fixed scratch.
  `instruction_effects` uses the guest masks before allocation. Resolve cache-dependent scratch only at emission,
  after `vec_prepare_operands` and the guard. A false result from `fixed_effects` leaves GPRs and flags to the
  emitter. Unknown vector effects still synchronize. Don't put helpers or side exits under a straight-line declaration.
  `relocate_simd_temps` only runs for MOVI/MVNI and ORR/BIC before the scratch flush. They have no GPR
  inputs. Reserve RAX and RCX across the whole run, including cache changes. A new immediate scratch register
  must be excluded there too. Live host flags can turn a freed RAX into an extra save/restore around LAHF.
  Run `make test-frost-effects` with Capstone to check host writes and cached vector reads, and test both cache modes
  for live NZCV. `make check` and Bifrost's `make verify` run it when Capstone is installed. A `check_body` call takes its
  vector reads and writes from `instruction_effects`, so the check tests what the allocator loaded; add only scratch and flags.
  Add each checked translation unit to `FROST_CHECKED`. Keep the class declaration identical across builds.
  `check_body` accepts a separate allocated GPR result and defaults to straight-line code. A guarded vector
  transfer starts after its guard, with the original fault snapshot. A cold exit has its own contract.
- `conversion_effects` describes both integer-to-FP IR forms. MOVD must drop the high half of an unsigned
  W source before CVTSI2S converts it as a signed 64-bit value. The scale may reuse staging only after that
  conversion. Reserve both U64 scratch registers before the split. `BodyFlow::U64Conversion` checks
  that JNS targets the small conversion after JMP and JMP skips just that conversion.
- `SIMD_STRUCT_MEM` is LD2-LD4/ST2-ST4 (multiple structures) and does not end the block, unlike the `SIMD_NATIVE_STRUCT`
  helper that still serves the replicate loads (`LD2R`-`LD4R` and `LD1R` `.1d`) and register lists that wrap past V31. The translator emits the
  post-index base update as separate IR after it, so the op itself never writes a GPR. Its guard covers the whole span
  (a store always checks the page flags, a load only while software checks are on) and steps the guest instruction on any failure, and `compile_ir_inst` emits it before the vector cache is
  switched off (`struct_guard_emitted_`): the fault exit publishes dirty pinned vectors only while the cache is active.
  `compile_simd_structure_` uses XMM0-2 and XMM12-15 only; `fixed_effects` declares that clobber set (0xF007) and the
  registers read or written, so change them together. A post-index `Rm` is any of X0-X30 and only 31
  selects the immediate: the interpreter, the helper and the translator agree, and `jit_neon_struct` checks X30.
- `SIMD_STRUCT_LANE` is the single-lane `LD1`/`ST1` and the LD2-LD4/ST2-ST4 single-structure form: one element of each named
  register at `base + i*size`, with the post-index as separate IR. It is a cached vector op, not a memory boundary: a load
  reads *and* writes its destination so the other lanes stay in the allocator's XMM, and `compile_simd_lane_` inserts with
  `pinsrq`/`pinsrd`/`pinsrw`/`pinsrb` or extracts with `pextr*` in the live slot. For single-register D-lane LD1/ST1,
  Q selects the lane. Low D lanes of multi-register forms still use the helper. QEMU checks that only the
  named lane changes, a 64-bit arrangement keeps its upper half and the immediate post-index moves by `count*size`.
  `jit_neon_struct` checks all four element sizes and both widths. Hosts without SSE4.1 step the instruction through
  `emit_call_interp`. XMM0 is its only scratch; adding a clobber set or `memory_operands` would turn it back into a boundary.
- `SMADDL`/`UMADDL`/`SMSUBL`/`UMSUBL` (and `smull`, `umull`, `smnegl`, `umnegl`) are not IR ops: the translator lowers them to `SEXT`/`ZEXT`
  32, `MUL` and `ADD`/`SUB`, so the allocator sees them. Do not bring back a fixed-register emitter for a multiply form. `IRInst::aux`
  carries SIMD element and lane numbers; no op keeps a vreg in it. `jit_maddl` compares against a multiply-free reference: a C
  widening multiply compiles into the instruction under test.
- An `FP_CMP` directly followed by a `BRCOND` that ends the block (Lean only, any condition but AL/NV; not a mid-block exit) leaves raw `ucomis` flags: the host
  flags are in no convention then, only `fp_raw_flags_live()` (the op index of that BRCOND) says so, and the branch picks one jcc
  and swaps the compare's operands where `fp_raw_flags_cc` says. EQ/NE add a `jp` (unordered sets ZF): EQ hops over its `je`, NE
  takes the branch. Nothing but
  that BRCOND may read them: every exit that needs NZCV converts them with `materialize_fp_raw_flags_to_pstate` before its pack,
  on both paths. A new consumer or an op between the two must not see `fp_raw_flags_live()`; `jit_fcmp_branch` covers every
  condition and exit shape.
- `FP_CMP` (not `FCCMP`) leaves SUB-convention host flags (`flags_in_host_`, `flags_from_sub_`) with no pstate store when its
  consumer, found past constants, moves, register loads and adds, is a conditional branch or an integer select; `mrs`
  and anything else keep the branchy pstate sequence (jumps on the compare's own PF/CF/ZF, never `pushfq`), which measured faster
  when the outcome is predictable. The choice reads
  `cur_insts_`, the Lean block being compiled (null elsewhere, where the pstate sequence is used); either path is correct.
- An `FP_CMP` whose selects follow it (`FP_CSEL`, or `CSEL` with any condition but EQ and NE) opens a window up to the last of them
  (`plan_fp_select`, `CodeGen/FloatSIMD/CompareSelect.cpp`; demand allocator only). In it the host flags are raw `ucomis` flags or
  nothing at all: only `emit_fp_select` and `resolve_arm_cond_with_carry` may use them. An op let into the window must keep RFLAGS;
  `clobber_flags` closes the window early, storing NZCV, should one not. A select that needs the compare's operands after one of them
  was overwritten ends the window. `jit_fp_runs` covers every condition with NZCV read, overwritten and compared with zero.
- `CCMP`/`CCMN` leave their result in the host flags on both paths (`flags_from_sub_` = CCMP) and store nothing. Every
  allocation happens before the condition's jcc so both paths end with one register state; the false path loads the
  immediate through `mov eax; add al, 0x7f; sahf`, saving RAX when it is mapped. It takes a
  constant src2 that only it reads as an immediate (64-bit needs an imm32 fit). AL and NV always compare.
- A single LD16/ST16 and a single-lane LD1/ST1 of one register in Lean are `compile_guarded_vector`: the scalar
  guard, then one `movupd`, `pinsr*` or `pextr*` on the live XMM, and unguarded like a scalar access where
  `access_unguarded` allows it. A 16-byte access keeps its page checks in its own tail: the shared cold stubs exist
  for widths up to 8 (`flush_deferred_guards` checks `g.width`). LD1/ST1 lists of two to four Q registers use
  `compile_guarded_vector` with an inline software check of the full span even in unguarded mode. Keep the
  checked address live until the final transfer. Check write permission for ST1 before the first store.
  Broadcast STP and multi-register lane forms keep `emit_memory_guard`. See `jit_neon_struct` for page-edge retries.
  The inline LD2–LD4 and ST2–ST4 emitter uses RAX for the address and RDX for shuffle masks. Update its
  scratch mask in `fixed_effects` if a new lowering uses any other GPR.
- A load whose guard has no recovery stub (`emit_memory_guard` for pairs, structures and several lanes, and the register
  lists in `compile_guarded_vector`) reads the first and last byte of its span in the guard, as registered fault sites that
  lead to the guard's own cold path. A page lost to a shrinking file
  faults there, with the state from before the instruction; the access itself has no site and would kill the process. In
  `emit_memory_guard` that read also stands in for the page flags while software checks are off. A store must keep them: a read
  proves no write permission. `jit_neon_struct` closes either page of a crossing LD2-LD4.
- A store must not read its destination first: that memory may be write-combined (a game's buffers on the graphics card), where a
  read takes hundreds of nanoseconds or more. A vector store of several registers changes no register, so each of its host stores is
  a fault site, and the step after a fault repeats the ones already done: lists through the guard's exit, `SIMD_ST16` through the
  recoverable guard, ST2-ST4 through one deferred exit (`struct_stores_have_sites`, `defer_struct_store_exit`), whose state is taken
  after the instruction. A new store lowering needs the same. `test_truncated_file` in `Tests/Unit/frost_cpu_api.cpp` covers both.
- `SIMD_SCALAR_DUP` overwrites the whole destination. Read the source first even for an alias
  and clear all bits above the selected element (`jit_scalar_dup`).
- `SIMD_PERMUTE` (ZIP, UZP, TRN) and `SIMD_INS` are cached vector ops (`vec_inst_operands`; an element insert
  reads Vd). Their cache-off paths read and write `cpu.v`, and a cached operand without an XMM would fall to
  `emit_call_interp`, which the allocator does not expect: the admission scan guarantees the XMMs.
- An operation that `vec_inst_operands` does not name writes every cached vector back and makes later readers reload it, which costs far
  more than the operation. A new vector emitter works on `vec_source`, `vec_op`, `vec_shift` and `vec_commit` (`SIMD/Encoders.cpp`, opcodes in
  `SIMD/LaneOps.hpp`), keeps its scratch to XMM0-2 and gets a row there. The same body then serves blocks without the cache.
  XMM3 and up are free only without it: give them to `vec_source` as scratch, never to anything else. A form that may still step has one
  predicate for the scan and the emitter (`simd_xtn_inline`, `simd_shrn_sat_inline`, `simd_mul_elem_inline`, `aes_inline`).
- AESE and AESD have the state (Vd) in `src1` and the key (Vn) in `src2`. The tests of a stop at an interpreted step (`frost_cpu_api`) use
  `SSHR .2d`, which has no native form. Whoever gives it one must pick another vector op there, or they test nothing.
- Block growth past the cap is only for loops (`selfloop_extent`, at most twice the cap); its look-ahead
  reads mapped executable pages directly and must stay a hint that adds no code-word dependency. A known block start inside
  the loop does not cut it when the words show the loop closing on this block's start (`selfloop_extent`, or
  `side_exit_loop_extent` for a loop whose inner branches all leave); a tail that loops to itself still splits.
  `jit_mt_publication` (entry-order loops) and `fcmp_loop_exit` cover it.
- `WIN_REG` (R10) holds the window base for a whole chain: the entry setup (`emit_entry_setup`) loads it once, and a chain entry, an IBL probe hit or an MT edge
  jump enters past that load, so nothing reloads it per block. Every path that calls C++ and then continues in generated code must save
  and restore it around the call (`emit_push(WIN_REG)` / `emit_pop(WIN_REG)`, with `emit_call_aligned` told about the push); a path that
  ends the frame need not. A new call site, or a new entry that skips the entry setup, keeps that contract. A build with a compare-and-trap
  of R10 at every chain entry (a temporary `cmp r10, imm64; je; ud2` after `chain_entry_off_`, not kept) caught `emit_native_libc_entry`,
  which called its helper without saving R10; `native_libc` and `jit_native_libc` run it.
- Guest data TBI (`Memory::data_address`) is on for the Android profile, and for a Linux guest from its first `PR_SET_TAGGED_ADDR_CTRL` enable until
  `execve`; `Emulator::set_data_top_byte_ignore` renews the JIT then (or invalidates it all when a retired instance still waits).
  Every native data access untags its final address
  (base + offset) with `emit_untag_data_address` in a scratch copy before the page checks and, except under a late strip, before
  the bound compare; the guest register keeps its tag.
  Where `WIN_REG` holds the window base (the Lean scalar and 16-byte
  guards, whose bound compare reads the header page through it) the untag is one `and reg, [WIN_REG +
  Memory::JIT_UNTAG_MASK_OFF]`; call it with `window_valid = true` only there. Elsewhere, where the limit
  is an immediate and `WIN_REG` may not be loaded, it stays `shl reg, 8; shr reg, 8`. With BMI2, `compile_guarded_mem` untags with `bzhi`
  (`untag_with_bzhi`); in a pinned loop without a late strip `select_arch_pins` may reserve the next callee-saved pin register for its count (`tag_count_reg_`,
  56) when an arch pin exists and every temporary still fits. The block loads it right before `block_body_start_off_`; nothing stores,
  passes or writes it after that. A wrong count only sends accesses through the bound check to the interpreter, so tests see it as
  slowness, not a wrong result: check the loop's dump (`BIFROST_CODE_DUMP`). A new access path that skips the untag is correct but interprets every
  tagged (Scudo heap) access. `data_tbi()` is part of the disk-cache fingerprint, and an instance whose setting changes after it opened a cache stops
  using it (`disk_cache_ready`). `prctl` (`Tests/Apps/test_prctl.c`) covers a Linux guest turning it on.
- Late strip (`lazy_tags`, `lazy_tag_strip`): with `Memory::late_tag_strip` a gated scalar, pair, lane or Q access compares the raw address,
  which a tag puts past every bound. Its tail (`DeferredGuard::lazy_tag` in `flush_deferred_guards`) strips `effective` in place, tests the gate
  again and returns to the access, or goes on to the page checks. `effective` must be the access's own scratch, never a mapped guest register,
  and the tail's jump and call offsets move with a relocated self-loop tail. Covered accesses that cannot reuse the scratch, LD1/ST1 lists,
  atomics and inline guards strip first. The host sets the policy before it turns data TBI on, because existing code keeps its order:
  Bifrost's `Emulator::set_data_top_byte_ignore` picks it for the Android runtime, whose apps have no heap tags, and not for a Linux guest
  that enables the tagged-address ABI, where every heap access would take the tail (CoreMark +27% cycles). The default is off.
  `jit_lazy_tag` runs `jit_guard_stubs` and `prctl` through it and checks the `-v` count.
- A scalar FP load or store is `LOAD_MEM` + `FMOV_G2F` or `FMOV_F2G` + `STORE_MEM`,
  never `SIMD_LDST`: that op is not cache-compatible and would veto the XMM cache
  for the whole block. Vd is written only after the load, so a fault leaves it intact.
  In Lean a 4- or 8-byte `LOAD_MEM` read only by the next `FMOV_G2F` (`fp_load_`) loads straight into the
  register's cached XMM with `movss`/`movsd` (a registered fault site, slot claimed before the guard captures
  the layout) and the `FMOV_G2F` emits nothing. Of an `LDP` pair the first value waits in XMM0 and the second goes to its register:
  a fault in the second load must find both registers unchanged. A scalar result written to a cached XMM leaves every bit above it
  zero (`vinsertps`, `xorps; movss` or `movq`), so the vector cache's `fp_zero_hi` is free that op (`fp_hi_zeroed_vreg_`, reset
  per op). A block whose FP code is all scalar uses the vector cache too (`vec_cache_may_enable` needs only one FP register);
  the lo-only FP cache, which stores a zero to `v_hi` after every scalar result, is the fallback when the vector cache
  declines (a conditional skip that needs one fixed layout). Its zero store stays `pxor; movsd`; an immediate `mov qword` has
  not been re-measured since the operand copies changed (below).
- Scalar arithmetic, compares, `fsqrt`/`fabs`/`fneg`, `fcvt` and `frint` (not FRINTA) read cached operands in place
  (`fp_resolve_operand`, `emit_fp_scalar`, `emit_fp_ucomis`). A VEX form is emitted only when an operand is a pin (XMM3-15,
  so FMA3 and AVX are there); the scratch result then holds that operand's upper bits, which the width rule below covers.
- Standalone indexed packed FMA may broadcast into the tentative result and add the
  old pinned accumulator as a source. The guard still sees the scratch result, and the
  original operands survive a cold replay. `jit_simd_fp_indexed` covers active lowering.
- With the demand allocator, scalar FADD, FSUB, FMUL, FDIV, FNMUL, FABD, FSQRT, FNEG, FABS, FMOV and the FMADD family (not by element)
  compile through runs (`plan_fp_runs`, `emit_fp_run_op`, `CodeGen/FloatSIMD/FloatRuns.cpp`), not the per-op emitters. While a
  run is open its registers can hold a NaN with x86's sign, and XMM1-2 its saved values. What may stand inside it is in
  `stays_in_fp_run`: pure integer ops, `LOAD_REG`/`STORE_REG` and guest accesses that `guards_scalar_access` accepts, but nothing that
  leaves, calls (CRC32 is pure but calls), uses XMM1-2, reads a register the run wrote or loads one it used. Every other way an
  access can leave or fault must repeat the run first, as its fault exit does (`DeferredGuard::run`, `open_fp_run`). A
  new kind of member must pass a NaN operand on into its result; FMAX, FMIN, compares and selects don't, so they end a run.
  The cold half repeats the run by instruction word (`StateRecord::Run`, `jit_fp_word_step`) and can't fail, so these ops need no
  `recovery_reads`. `jit_fp_runs` compares each run with its operations done alone,
  and what a signal handler sees when an access inside one faults.
- Packed FADD, FSUB, FMUL, FDIV, FMLA and FMLS on Q registers and `MOV Vd.16B, Vn.16B` form runs of their own in the same code (`RunOp::packed`), apart
  from scalar ones. `RunOp::passes` leaves out a register that is read only by lane: a NaN in its other lanes doesn't reach the
  result, so it still needs its test. SIMD_LD16 and SIMD_ST16 of one register may stand inside (`guards_vector_access`). One FADD, FSUB, FMUL or
  FDIV alone keeps its own emitter and its repair. When the test finds a NaN, `repeat_packed_run` restores XMM1-2 and compiles the
  operations again without runs, in the cold path; the record and the interpreter are for a value that has left its XMM, and for faults. Don't send every packed NaN
  to the interpreter: Umamusume's vectors carry one in an unused lane all the time. `compile_packed_fp_group` is left for `compile_fma_loop` only.
  `jit_simd_fp_runs` covers this.
- `scalar_write_bytes` says which bits a scalar write leaves zero; a wrong answer there puts stale bits above a result.
- A scalar accumulator (`scalar_accumulator`: FMADD and its variants, FADD, FSUB, FMUL, FDIV) is updated in place only with
  the demand allocator and a proof that the bits above the result are zero (`forward_acc`). `vec_cache_may_enable` drops that
  proof on unknown effects and tracks S and D separately. Its source is an earlier write in the block or, in a self-loop, the
  loop's own last write: then `emit_accumulator_check` tests the bits at the entry, so every way to the body start that is not
  the terminal back edge must pass that test. Keep XMM0 intact until the NaN branch; `flush_deferred_fp_steps` restores the
  saved pin before publishing guest state. A VEX result takes its upper bits from the first source, so only FADD and FMUL may
  swap their operands to put the accumulator there.
- A failed entry check retires the block and adds its pc to `unclean_accumulators_`; the loop then copies for good. It must
  always retire: a block left in place would fail again without running. Differential replay (`BIFROST_JIT_VERIFY`) and
  recording compiles don't use the loop's proof. `jit_fma` checks aliases, a D-to-S transition and an invalid operation;
  `jit_fp_accumulator` covers the loops, on threads too. Its default run reaches the in-place form (the NaN restore) and
  `leftovers` the entry check: a test of one says nothing about the other.
- Signed GPR-source fixed conversion uses the allocator's register directly. A full vector
  result can use the exact scale as the upper-lane source of VEX scalar multiply: MOVD/MOVQ
  already cleared those bits. Keep the lo-only cache's separate architectural high-half write.
  `jit_int_fp_conv` checks both input and output widths and the complete vector contents.
- Generated code runs with MXCSR matching guest FPCR.RMode and FZ (`HostFloat.hpp`). Enter it only through
  `GuestFloatScope`. A helper it calls that may run a syscall, an interpreter step or more guest code needs
  `HostFloatCall`, which also applies a changed FPCR on return; that is why `MSR FPCR` is an interpreter step. MIN/MAX
  need `emit_fp_minmax_flush`. x86 FTZ tests for a tiny result after rounding and Arm before, so a result that rounds up
  to the smallest normal is kept under FZ (known gap). FPSR exception flags are not collected from native arithmetic.
- Scalar `FRINTI`/`FRINTX` use the nearest-even instruction only when guest FPCR.RMode and FZ
  admit it. Guard failure and NaNs share the usual FP cold step; the guard can only skip scratch
  work before the result write. `FRINTX` compares against the original lane and adds IXC to FPSR,
  while `FRINTI` does not. The vector helper uses the same guest semantics as the interpreter.
  `jit_fp_frint_current` checks results and status across rounding modes, FPCR controls and aliases.
- `fp_load_operand` copies a pinned operand into scratch XMM0-2 with a full `movaps`. A merging `movss`/`movsd` waits for the
  scratch's previous value, which chains every scalar op of a block into one dependency (anim kernel +27% cycles once the
  zero store's `pxor xmm0` no longer broke the chain; that `pxor` is also why `mov qword` once looked 30% slower). Nothing may
  read a scratch register above the operand's width: results leave through `vinsertps`, `xorps; movss`, `movq` or a narrow store.
  `jit_fp_ldst_cache` checks the upper lanes of scalar blocks against QEMU.
  A whole-vector result with Q=0 (`store_vec`) is different: zero it in the XMM (`movq xmm, xmm`) and store 16 bytes, so a later 16-byte
  reload forwards; callers must not use the XMM's upper half afterwards.
- Vn is `CPU::v[n]`, 16 contiguous bytes (`lo` bits 63:0, then `hi`), addressed as `vlo_off(n)`/`vhi_off(n)`; byte `b` of
  Vn is `vlo_off(n) + b`. Move a whole register with one 16-byte access (`load_v16`/`store_v16`), never a lo/hi pair, but the
  lo-only scalar FP cache stores 8 bytes: its XMM does not hold `v_hi`.
- Saturating narrowing shifts (`SIMD_SHRN_SAT`) add the rounding bit after the shift, `(x >> s) + ((x >> (s-1)) & 1)`, never `x + 2^(s-1)`
  in the source lane (that wraps). The translator takes the shift from `immh:immb` (source bits minus the field) and the
  source lane size from `immh` (twice the destination's); 64-bit sources are left to the interpreter by
  the translator. `jit_shrn_sat` (matches QEMU) covers every subop, shift and half.
- Native saturating integer SIMD must set FPSR.QC like the interpreter
  (`emit_simd_qc_unless_equal`, or `emit_simd_qc_if_nonzero` with a mask of the
  saturated lanes; with Q=0 the unused lanes must not reach either); differential
  verification does not compare FPSR, so check it against QEMU. `jit_native_simd_gen`
  and the helper host test hash QC, over integer corner inputs as well.
- Scalar `FCVT{N,P,M,Z,A}{S,U}` round XMM0 to an integral value, convert it, and test the result once: x86 gives the smallest integer for
  a NaN and for a value out of range. Then `emit_f2i_saturated` works out Arm's answer after the block and goes back, so it may use only
  what the op had cleared (RAX, RCX, XMM0-2). A W result is zero-extended by the op itself. `jit_fcvt_int` checks every form against integer
  arithmetic on the input bits, also in a loop with both kinds of values. `FP_F2I_FIXED` (fraction bits, or a SIMD-register result) narrows an unsigned
  32-bit result with an unsigned compare: a scaled input in [2^63, 2^64) leaves bit 63 set and must saturate, never read as
  negative. `jit_fcvt_fixed` checks those forms.
- Translation cost counts: a pass that costs more translation time than the code it saves is not worth running on every block
  (`[JIT] compile:` in `-v`; the scalar SSA pass was dropped for that and later removed). Per-block state
  that only a debug mode reads is built only in that mode: `record_verification_stores` runs under `BIFROST_JIT_VERIFY` alone, so
  anything new that replay needs from a block must be recorded there too. Clearing a 4096-entry table per block is a cost, and so is a hash
  node per vreg: `optimize_ir` keeps its per-block state in thread-local `EpochTable`s (O(1) clear, no allocation), so a new per-block map
  keyed by vreg or ARM register belongs there, not in an `unordered_map`.
- A change to the code the JIT makes changes `Tests/Host/frostinst.txt` too: read what `make test-frostinst` says got longer,
  run `make frostinst-update` and commit the listing in the same commit. An entry stands for code that programs really run;
  add one with a new lowering that matters, and give it start values (`given`) with which it takes the usual way. It proves neither
  correctness nor speed, and shows code that did not run only by its size.
- Run `make verify` and relevant guest regressions after behavior changes. A
  file split also needs a complete link/library build: missing definitions and
  old archive members can evade per-file compilation checks.

## State and publication contracts

- An op that writes an architectural GPR directly has a `Value` destination in `Ops.def` and a guest register's number in `dest`: the
  forwarding cache and pin selection follow from that (`IRInst::writes_gpr_directly`).
  Flags-only ops such as CCMP/CCMN do not write placeholder GPR destinations, and an op's FP-register form
  (`FP_F2I_FIXED` with `fp_reg`: `fcvtzs s0, s1 [, #fbits]`) writes Vn, so it claims Xn in neither: a later
  `x0` read skipped the store before it and DSE dropped that store. `jit_int_fp_conv` covers it.
- After a direct write, vregs 0-31 name values in the forwarding tables, so `STORE_REG` to a register also drops every
  cache entry, copy and constant held for that register's own vreg. Without it `umov x5; mov x8, x5; mov x5, #0x3f`
  gave x8 the new x5 (zstd -12 crashed). `jit_fwd_direct_write` covers it.
- An IR op that reads or writes `cpu.regs[]` by an index its fields don't name must have `kAnyGpr` in `Ops.def`, which makes it a barrier in
  `optimize_ir`'s forwarding pass and its dead-store pass (`SIMD_NATIVE_*`, `CALL_INTERP`, `SVC`, calls, `ATOMIC`). One that names it in `src1`
  has `Gpr` there. An LSE `ATOMIC` also forces the block-wide forwarding veto (`kAtomExclusive*` names its registers as vregs and does not).
  `LDXR/STXR/STLR_FAST` use vregs and need neither; `jit_llsc_native` covers registers across them in one block.
- The dead-store pass also clears at every op of kind `Vector`: its emitter may call `emit_call_interp`, and a stop request at that step leaves the
  block, so the rest runs from `cpu.regs[]`. An op of another kind that can step needs `kFaults` or `kAnyGpr`. `test_stop_between_two_writes`
  (`frost_cpu_api`) covers it.
- A pre-call pinned-vector writeback must include values written anywhere in a
  loop block, including writes after the call that carry into the next iteration
  (`vec_cache_writeback_all_pinned`). That covers `emit_call_interp`, which cached
  vector emitters call for forms they cannot lower (64-bit SSHR/SSRA/SRSRA). `jit_neon` covers it.
  The same holds for a loop's GPR pins: `emit_call_interp` stores every pin, mapped clean or not, because a step that is
  stopped or faults leaves through an exit that stores no registers. `test_stop_in_interpreted_loop` (`frost_cpu_api`) covers it.
- A back edge may skip the NZCV store only when nothing in the loop can observe the previous iteration's flags before the first setter; a mid-block
  `cbz`/`tbz` exit can (`flags_loop_carried_`). A new kind of mid-block exit belongs in that scan. `jit_side_exit` covers it.
  So does every new NZCV reader: `MRS` from NZCV and `is_flag_op` (`frost_cpu_api` covers both) and interpreter steps are there.
  The single-thread pinned countdown is an exception: its load guards preserve entry NZCV on the first trip and reconstruct the preceding
  subtraction's flags on repeat trips. Keep the entry counter snapshot outside the internal back edge. Don't admit flag readers or faultable
  instructions between the moved subtraction and its branch. `jit_countdown` covers both arithmetic paths and their exit flags.
- An exit may omit its NZCV store only through `exit_flags_dead` (public Lean
  compiles): the successor's first words must overwrite all four flags
  (`ADDS`/`SUBS`/`ANDS`/`FCMP`) after nothing but flag-neutral, fault-free, non-branching
  integer or scalar FP data-processing instructions (`fcsel` and `fccmp` read the flags and end the scan as live;
  FP loads and stores are other classes and also end it). A successor that merely does not read the flags proves nothing.
  `FP_SCALAR` with bit 30 set is not an allocation check: execution can still raise SIGILL.
  Stop there so the handler sees the incoming flags (`jit_nzcv_fault`).
  Extend `scan_nzcv_prefix`'s neutral list only with instructions that cannot fault, trap,
  branch or read NZCV. The words become a block dependency (`flag_dep_table_`, checked
  by `invalidate_range`, `remember_code_granules`, `staged_entry_invalidated` and
  `block_code_unchanged`); keep all four in step. `BlockEntry` is read on every dispatch
  lookup: variable-size per-block data belongs in an append-only side table, not in it.
- Materialize lazy NZCV before flag-clobbering allocation or operand emission.
  Respect each flag helper's scratch set and ARM carry versus x86 borrow
  convention. Keep cross-block NZCV observable through flag-neutral successors.
- If codegen executes the interpreter, represent that effect as `CALL_INTERP`;
  fallback counts, verification, pinning and region admission depend on it.
  The exception is the FP NaN cold step (`emit_fp_interp_step`), which runs
  only for exceptional values. It commits, single-steps and reloads, and an op that
  uses it writes Vd only after its guard. Lean emits it after the block
  with the layout captured at `emit_fp_cold_tail` (as for vector guards), so the hot
  path falls through; at most two branch sites share one step.
  The step is a call to `fp_step_stub_` and a `StateRecord` (host register to guest register, vectors that can be newer than memory);
  `jit_fp_record_step` does the rest in C++. A register the step must publish goes into `emit_state_record`, and into the long form that
  a JIT without cold stubs keeps. The jump behind the step stays between the call and the record: with the record first, the
  CPU mispredicts every return (+8 ns).
  Cached packed FADD/FSUB/FMUL/FDIV try `emit_packed_nan_fix` first (operands in XMM1 and XMM2, then `nan_fix_stub_`). It relies on x86 returning
  the first NaN operand, so the operands it gets must be in the order of the instruction it follows. When it gives up, XMM0 and every
  register from XMM3 on must be as they were. Umamusume needs this repair in every pass of a bone loop: keep it out of C++.
  FMLA and FMLS (`PackedNanFix::acc`) use `emit_fma_nan_fix_body` (`fma_nan_fix_stub_`) instead: accumulator, first factor (negated for FMLS) and second factor
  in XMM0-2, the whole result back in XMM0. It picks the NaN itself, since x86 and Arm rank three operands differently, and uses up XMM0. A new shared stub
  also goes into `stub_offset`, `kStubs` and `Compilers.cpp`. `nan_triples` in `jit_simd_fp_nan` checks every three special values.
  Changes of PC/stop state must return to the dispatcher through the proper exit.
- Native BL/BLR calls honor exit-group, callback stop sentinels and bounded host
  call depth; unwind without restoring stale caller state.
- A single-thread self-loop back-edge is a patchable `jmp rel32` slot behind the poll-page read (the epoch poll's `je rel32`
  without a page), patched to the body or, when the demand-slot layout needs reconciling, to `emit_selfloop_reconcile_stub`'s
  out-of-line stub. Reconcile code must never precede the slot: a protected page, a moved epoch, an unpatched
  slot and differential replay (which zeroes the rel32) all fall into the exit emitted for the
  layout at the branch. The MT edge orders its checks before the reconcile for the same reason.
- Use actual reservation bounds via the shared window-limit helpers
  (`emit_window_bound_cmp` reads a header-page table through `WIN_REG` and returns
  the jcc condition: `jae` against a table, `ja` against `emit_window_limit`, which
  is for code whose `WIN_REG` is not the window base). Software checks go on and off
  while compiled code executes (userfaultfd registered missing pages,
  `Memory::software_check_page`): scalar guards read the gate table, which is 0
  while they are on, and their checked path compares with the real bound before the
  page flags; other emitters test the flag. Read either at every access, never hoist.
- Published code/metadata outlive in-flight CPUs. MT publication/invalidation changes one thing in live code, the rel32 of an edge's
  `jmp` or `call` (`MtCell::site`), with one 4-byte store inside an aligned quadword (`Rel32`, `emit_rel32_padding`): AMD64 manual volume 2, 7.6.1
  allows exactly that. Never write any other byte, never split the store, and never drop the padding. Preserve compiler
  locking, invalidation generations and target revocation. Once a block is published, its cells are written only under the exclusive table lock.
  - An edge that leaves for good goes through `MtEdge::retire`, which also forgets the site: tables can still reach the edge when its
    chunk's bytes belong to another block. `rewind_codegen` forgets the sites in the tail it drops, and `publish_block` retires the
    edges of an entry it replaces.
  - A recording and `BIFROST_NO_DIRECT_JUMPS=1` jump through the edge's data word (`edge_word`); `make_direct_jump` rewrites the recorded form at
    install. Keep the bytes in `emit_edge_jump` and `make_direct_jump` in step.
- Guest calls and returns pair up as host `call` and `ret` in MT chain-skip code (`CodeGen/Integer/ReturnRing.cpp`, which explains the layout;
  `BIFROST_NO_RETURN_RING=1` turns it off). RSP moves within the ring from block to block, so nothing may address the frame through RSP
  across a chain edge, and RSP stays 8 modulo 16 in a block body. A RET may leave through `ret` only after the 64-bit compare with its pair, and a pair's pc must
  be the pc its landing goes on to. A landing compares `jit_stop_pc` and has an edge of its own, so stops and retirements work as on any exit.
  `jit_return_ring` and `check_return_ring` in `jit_mt_publication` cover it.
- `emit_mt_chain_slot` reads the CPU through its `cpu_reg`: after an exit pops the callee-saved registers
  (ordinary frames) RBX is the caller's, so those pass RDI. Reading RBX there compares
  whatever the C++ caller left in it, which only crashes when the compiler happens to leave it null.
- `CPU_REG` (RBX) is the CPU's address plus `kCpuBias` (128), so an 8-bit displacement reaches the first 256 bytes of `CPU`: the fields
  block exits read, `pc`, `sp`, NZCV, x0-x25, x29 and x30. `CPU::regs` is a `GuestRegs` (`System/Core/GuestRegs.hpp`): indexed by register number,
  but x29 and x30 lie in front of x26-x28, so generated code takes a register's place from `reg_off(n)`, never `REGS_OFF + 8 * n`, and C++
  copies the file with `copy_to`/`copy_from`; `&regs[0]` is an array up to x25 only. Emit every CPU access through `emit_modrm_disp` (or the load and store helpers over it) with a
  plain struct offset; it subtracts the bias for `CPU_REG` and for no other base. A call argument needs `emit_cpu_address(reg)`, never
  `emit_mov_reg(reg, CPU_REG)`, and a host test that enters code by hand sets RBX the same way (`jit_emitter_slow_paths`). A field added in
  front of `regs` pushes a guest register out of that window. The offsets are checked in `Compiler/FrostJIT.cpp`.
- `cpu.jit_stop_pc` is a callback boundary that may name real guest code (`jit_mt_publication` sets it to a loop's own head and expects one
  iteration), so a published MT self-loop must honor it. It cannot change while the loop runs (only this thread sets it), so the loop
  compares it once per entry (`emit_selfloop_stop_entry_check`, before `block_body_start_off_`); if it names the head, the entry moves
  `cpu.jit_epoch_seen` 2^30 away from the epoch, so the first back edge's poll leaves, after one iteration as before. A block that holds the
  body twice (`loop_copied_`) would leave after two, so its entry steps one instruction in the interpreter and leaves instead. A block whose
  prologue ran before the MT decision (`selfloop_stop_hoisted_` false) compares in the back edge instead. For a pc above imm32 the
  compare covers the low 32 bits only (a false hit leaves early, never the reverse); do not load the pc into a register for it, and
  do not drop the check for targets that look unreachable.
- MT code stays bounded through `g_jit_preempt_epoch` (`Runtime/Dispatch/Preemption.hpp`), polled with loads only by
  backward edges and IBL probes; new native entries must call `jit_grant_lease(cpu)`, and before `bind_ibl`: MT
  probes have no generation check, so a lease taken after the table sync could accept a stale entry. Anything that retires or
  replaces code advances the epoch (`invalidate_dispatch_cache`). A retirement passes reason 0: it advances the epoch only, publishes
  the victims' pcs on a ring (`note_retired_pc`) and erases the retiring thread's own IBL entries, so every other thread drains those
  pcs in `sync_dispatch_cache` and erases just them (`ibl_erase`). Keep the release/acquire pair on each slot and recheck the head
  after reading. A writer can reuse the first unread slot before advancing the head, so a gap of exactly the active capacity
  already requires clearing all three local caches (`jit_mt_publication`). Select storage once on the shared core before
  dispatch. Use the same capacity for both masks and both checks. Never switch a live ring or free the larger one before
  quiescence (`jit_cache_worker`). Every other reason bumps
  `cache_generation_`, which does make every thread drop all of its dispatch caches and IBL; keep that for anything a stale entry
  could still name.
  Forward static edges and paired returns carry no poll. In the ordinary layout MT `BL` calls through its edge's data word.
  A test that expects an MT indirect branch to chain must allow for the ticker ending the lease between the grant and
  the probe, which exits to the dispatcher with correct state (`jit_mt_publication` retries when the epoch moved).
- ST code reads the poll page (`Runtime/Dispatch/PollPage.hpp`) on backward chain slots (`emit_st_slot_poll`, R11, in front of the slot) and on
  self-loop back edges (RAX). A request protects the page, and the fault handler goes on `kPollExit` (12) bytes after the read, so keep
  the read plus the slot that long and the exit right behind them. `run_block` and `jit_call_helper` unprotect it before
  `jit_take_request`, never after: a request in between would be lost. `detach` it before unmapping the code: a request may be running on
  another thread. `invalidate_dispatch_cache` protects it too while ST code is on the stack (`StCodeScope`), and `enter_multithreaded`
  for good. Recordings, a JIT without fault sites, the slots under `BIFROST_NO_CHAIN_SKIP=1` and `BIFROST_NO_POLL_PAGE=1` compare the
  epoch instead (one `mov eax,[moffs64]` with RAX). ST IBL probes keep the 256-edge budget.
  ST self-loops keep the normal branch layout: the MT inverted one measured 4.6% more CoreMark cycles there (JIT history,
  2026-12-18).
  `enter_multithreaded` leaves ST self-loop slots patched; the held page (or the ticker) ends those loops. Without a ticker the epoch
  moves on retirement and on `jit_request_preemption` (`queue_host_signal`, `frost::CPU::stop`), which also counts the request
  in `g_jit_preempt_requests`: `run_block` takes it right after the lease (`jit_take_request`) and returns before running code,
  and `jit_call_helper` takes it before re-entering a callee and sets `jit_dispatch_requested`, so nested generated frames
  unwind to the depth-0 dispatcher. A dispatch loop that can run above live generated frames (the SDL callback loop in
  `call_guest_function_impl`) clears `jit_dispatch_requested` on every pass. `frost_cpu_api` (stop from another thread, four
  loop shapes, also at random moments, the page itself, both chain layouts, part of `make verify`) and `alarm_spin` (a signal ending a spin in `main` and in a called
  function) cover it.
- `IblTable::resize` sets `pc_mask = mask << 2`. Only the table index may use a 32-bit
  PC. The probe compares the full target and keeps the same scaled address through the
  final jump. `IblTable::slot` and `emit_indirect_branch_probe` compute the same slot (the low PC folded with itself
  shifted by `IBL_FOLD_SHIFT`): change both together. A mismatch still runs correctly, but every lookup misses, so time it.
  `jit_dispatch_cache_growth` covers growth and replacement, `jit_mt_publication` two libraries' equal offsets.
- The probe tests neither the call depth, a missing table nor `jit_stop_pc`; `cpu.jit_ibl_table` carries all three. It is never null: a CPU starts on
  `no_targets_`, whose one entry never matches. `bind_ibl` keeps that table while `jit_call_depth` is nonzero, `emit_call_depth_guard` binds it before a
  nested call, `jit_call_helper` binds the thread's table again when it leaves the outermost one, and differential replay binds it for its one
  block. `bind_ibl` also erases `jit_stop_pc` from the thread's table, so set that pc before the native entry, not during it. `jit_mt_publication` covers
  a warmed stop pc and a nested return.
- Several threads compile at once in MT code ([guide](../../Docs/JIT.md#several-compilers-at-once)). Codegen reads the core's tables only through
  `with_table`, keeps nothing that points into one, and changes none: what a compile creates goes into the compiler's own containers and
  `adopt_staged` moves it (rebase a new kind of offset there, empty a new container in `discard_staged`, and copy a new member that codegen
  reads in `FrostJIT(FrostJIT& core)`). Counters belong to the core (`core_->`), and so do addresses in generated code. Route publication
  through `publish_or_stage` / `publish_translation`. Invalidation paths that skip the exclusive lock must log their range with every in-flight compile.
- A compiler writes only inside its leased chunk: code, fault sites and rewinds. Sites and rewinds at exactly `code_lease_end_` belong to the next chunk, which
  another thread writes. A compile that stops early must leave `prev_max_vreg_` at 4095. To test this, build with `kCodeChunk` at 32 KiB (leases
  fill eight times as often) and loop `jit_mt_compile.elf` hundreds of times: one lost fault site shows as a host SIGSEGV in about 2% of runs.
- Keep work under the exclusive table lock small, and never let one container grow by moving everything (`Sharded`, `SegmentedArray`, `PackedMap`). `Sharded` picks the
  shard by guest page: keys of one page must stay together, or lookups of neighbours miss the cache (11% slower translation). Allocate and copy before the
  lock (`prepare_publication`). Do not add a shared-lock read to the cold path of a compile: at eight threads one costs 1,300 to 4,200 cycles.
- `PcFilter` bits (`block_starts_`, `carry_tripped_`, `carry_hot_starts_`) are set under the exclusive lock before the insertion (and, in `carry_trip` and
  `carry_promote`, before the invalidation is logged) and never cleared: whoever inserts into `blocks_`, `carry_rounds_`, `carry_done_`,
  `carry_follow_taken_` or `carry_hot_` adds the pc first. Side-exit stub keys are the exception (ST only,
  never looked up through the filter).
- `mt_targets_` records keep their address while a compile may hold them (it finds them before it takes the table lock). Find one with
  `edge_target`, which stamps the epoch in `touched`, and empty them with `reset_edge_targets`, which stamps every one, never with
  `mt_targets_.at`, `reset` or `clear` while the JIT runs. The sweep after a compaction erases a record with no `in`, no `block` and `touched` older
  than `jit_generations::passed_epoch()` (`sweep_edge_targets`, which takes only each record's own mutex): no compile spans a dispatch
  boundary, so none still holds it. Whatever
  removes an entry from `blocks_` must clear `EdgeTarget::block`. A shard lock is taken inside the table lock or alone, and nothing is locked inside it.
- Cache maintenance and mprotect keep a contiguous block whose recorded
  instruction words (`code_words_`) are unchanged. A translation must depend
  on no other guest bytes: a new compile-time guest read must be recorded or
  must leave `code_words_count` zero. Callers pass a `CodeInvalidation` reason.
- Known-entry loop growth uses cached branch metadata only as a hint; actual
  translation retains all limits and records every absorbed instruction word.
- Lean deferred guard tails must restore the allocator/vector dirty state
  captured before the access and finalize fault-site offsets before publication.
  Inline cold and slow paths that the hot path skips may reload XMMs at
  runtime but must leave compile-time vector validity and dirtiness unchanged.
  W-form fusion (`scan_result_constraints`) must scope its
  encoding width to the ALU operation, preserving operand setup and lazy NZCV.
- Fault exits jump to a frame return already emitted in their compile unit
  (`emit_frame_return(true)`); block exits keep their own (a jump on the
  dispatcher-return path cost 10%). Reset `frame_return_off_` wherever a block compile starts (`rewind_codegen` drops it); never jump to another unit's.
- Lean cold tails (widths up to 8; a 16-byte access keeps its checks in its tail) call one
  copy per JIT of the page checks and jump to one fault exit
  (`emit_cold_stubs`, `use_cold_stubs`); FP steps and NaN repairs are shared the same way. A page-check stub preserves every register and answers
  in ZF, and its failing path must clear ZF. Call or jump to a stub only through
  `emit_stub`: a persistent-cache recording then notes which one (`stub_id`), and `install_cached` points it at its own JIT's copy.
  They are emitted before a JIT's first block, compiled or cached, or its blocks each carry an entry setup.
- `emit_call_aligned` with `preserve_flags` pads an odd push count with `lea rsp, [rsp-8]`, never `sub`/`add`: those
  write RFLAGS before `pushfq` saves them. The slow paths of `emit_load_mem`/`emit_store_mem` take any source register
  but R8/R9 (the store reloads its value from its own stack copy, since RDX and RCX are argument registers) and
  sign-extend exactly as the fast path does (4 bytes to 64 bits, 1 and 2 bytes to 32). They take any address register:
  it moves to RDX before the argument moves write RDI and RSI. `jit_emitter_slow_paths` runs them.
- RSI and RDI are allocatable (`ALLOC_REGS`, last in the order). Anything that calls C++ or runs a memory slow path first
  flushes and invalidates `ALLOC_CALLER_SAVED_MASK` (never a hand-written list), or saves and restores both, or ends the
  frame. Code that stays inside the block may not use either as an unannounced scratch. The default order reaches them
  only when the other ten are taken, so after a change here also build once with them first in `ALLOC_REGS` and run
  `make verify`, the `jit` tests and `sequence_fuzz.py`.
- After a change to loop pins, block exits, chaining, Carry or guarded accesses run `sequence_fuzz.py --programs`: only that mode
  has loops, branches, calls and memory, and runs a block often enough to promote it. It also covers indirect branches, the state a handler sees
  at a fault, rewritten code and two threads on shared cells (`--extras`), stops at interpreter steps, regions, signals and code from the disk
  cache, so run it after a change to those too. A new way to leave a block needs a way to reach it there. `--adb` compares with an Arm
  phone, which shows for the programs of two threads that a mismatch is ours.
- A bare `0x40` REX selects SIL/DIL over DH/BH: `emit_rex_if_needed` is only for operations
  with no byte register.
- An instruction past the SSE4.1/FMA3 floor is chosen from `CpuFeatures` at emit time (`has_bmi2()`, `has_lzcnt()`, ...), and the old
  sequence stays for hosts without it. A `BIFROST_NO_*` switch forces that sequence on any CPU, so tests reach the fallback; the
  persistent cache key hashes the feature bits and the switch values. A zero-extending `UBFM` field above bit 0 (`ubfx`) whose source
  is still needed is `rorx d, s, lsb` then a mask when BMI2 is there (`BIFROST_NO_RORX=1` turns it off); the VEX prefix carries R and B
  inverted. Nonzero immediate ROR also uses that encoding when its result and source are in different host registers;
  it replaces a copy and a rotate without changing the allocator or NZCV path. In-place and zero-count rotates retain
  their old encodings, including fused W zero extension for a zero count. `jit_shifted_operand_width` checks raw W and X
  results and retained sources. The 32-bit low-field AND uses the shared immediate encoder: a positive mask up to 0x7f
  fits imm8, but 0xff cannot be sign-extended from imm8. The 8/16-bit fields keep their MOVZX.
  `jit_bfm_extract` covers the bitfield form and `test_host_cpu_models.sh` runs it on Haswell.
  The plain AND immediate shares its extra unsigned-32-bit mask range with the single-consumer IMM lookahead.
  A 32-bit AND returns the full zero-extended value. Keep this separate from the folded ANDS path: X-form N must
  reflect bit 63, not bit 31. `jit_imm_flags_zext` observes X/W results and reads the guest flags.
  Variable scalar SHL/SHR/SAR use SHLX/SHRX/SARX on BMI2 hosts (`BIFROST_NO_BMI2_SHIFT=1` forces CL).
  The BMI2 body preserves RFLAGS. Keep the flag pack on the CL fallback. UBFM and SBFM can pack flags
  without invalidating GPRs because their shifts and masks use only the allocated destination.
  High-half multiplies use an allocated source, not fixed RCX. `jit_mulh_shift` checks aliases and live flags.
- Restore the complete ST chain-skip slot through `write_unpatched_slot`;
  its unpatched form is `kSlotNop5`. MT never touches a slot, only an edge's rel32.
- Per-block bookkeeping is the JIT's largest heap cost (~700k blocks per Android app;
  `[JIT] metadata MiB:` in `Runtime/Profiling/MemoryStats.cpp`). Keep `BlockEntry` grouped by
  field size, with 32-bit code offsets, and at 120 bytes (two cache lines with its pc; a `static_assert` holds it): what few blocks have goes to
  `BlockEntry::Extras`. `blocks_` and `mt_targets_` are `PackedMap`s and edges lie in `RecordSlab`s, so a new record shares no allocation and
  writes no neighbour's link: fork children share these tables with a Zygote page by page, and glibc loses most of a page beside each aligned one
  (`SlabPages` cuts them from mappings of its own). Single-thread `back_refs_` is exact and has no size cap or rebuild: `retire_blocks_locked` takes each
  victim out of its targets' lists, and `publish_block` and `register_side_exit_stubs` drop a replaced entry's references (`drop_out_back_refs`).
  Any new path that removes or replaces a `blocks_` entry must do the same, or the index grows for the life of the JIT. MT keeps no `back_refs_`: a block's edges hang on its
  `BlockEntry::edges`, the edges to a pc on its `mt_targets_` record, and only `link_mt_block`, `refresh_mt_edges` and the retire paths write their cells.
  Add a container to `dump_memory_stats` when you add per-block state, and to
  `release_resources` (`Runtime/CodeCache/Generations.cpp`) when it is per-block or generated code addresses it.
- The shared instance recycles its code chunks oldest first (`Runtime/CodeCache/CodeRecycling.cpp`, [guide](../../Docs/JIT.md#a-full-cache)).
  Code bytes are reused only after `jit_generations::fence` and `passed`: every thread acked a dispatch boundary with no generated frames
  (`cpu.jit_call_depth == 0` in `run_block`) or is parked in a syscall that C++ runs. So:
  - Every publication goes through `publish_block` or `adopt_staged`, which record the block's pc in its chunk (`note_chunk_publication`). A block
    published another way is never retired by recycling, and anything chained to it would jump into reused bytes.
  - An object that generated code addresses and that is made per compile is recorded in its block's chunk and reused or freed when the chunk
    drains, never when the block retires (Carry profiles and Lean budgets through `new_carry_profile` / `new_lean_budget`, a retired block's
    out-edges in `note_chunk_retirement`). A new kind needs the same.
  - `compact_side_tables` changes banks under the table lock and moves entries in slices. Under that same lock a live block's
    `side_bank` selects its words, flag dependencies, register pass and partial-entry stubs together. Stamp fresh entries before `collect_edges` reads the register layout and again at publication,
    including staged copies and ST side-exit stubs. A new reference to those tables must not survive an unlock without a fresh lookup.
    The walk goes by an entry's index, which it keeps while it lives; skip current entries, including a replacement published between slices.
    `jit_mt_publication` checks growth, bank transitions, invalidation, partial entries and edge lifetime.
  - Before the fence a round asks for a core-serializing `membarrier` (`drop_stale_instructions`), so no CPU still holds a jump to the retired
    blocks as it fetched it before the edge was rewritten.
  - Only drained edges can be destroyed. Recorded code names the edge's data word, never its slot in `mt_edges_`.
    Each edge independently owns its bookkeeping and retains its word's slab; sealing a lease drops only the compiler's owner. Check `reclaimed` under
    the lease lock; a concurrent lease can leave another sweep pending. A compaction also empties `retired_pcs_` (the recompile count
    can miss older retirements). `finish_compaction` sweeps dead `mt_targets_` outside the table lock, then prunes `code_index_`
    by `kPruneSlicePages` per hold at most. A new per-pc table that outlives its blocks needs a prune, not an unbounded exclusive walk.
  - `retire_blocks_locked` erases the found block through its iterator under the same table lock. Until that erase, helpers may change other
    tables and fields but must not structurally change `blocks_`; missing entries still need their history and link/cache cleanup.
  - A direct-call or patch record that names a code offset must be purged when its chunk is recycled, as `recycle_code_chunks` does for
    `pending_call_sites_` and `direct_call_sites_`.
  - A compile that rewinds to a saved offset must not take a new lease in between (the disk-cache proof compile never does).
  - Code shared by every block (the cold stubs) is pinned through `pin_code_range`.
  - A sealed chunk has an immutable pc list until the next lease, even if a request to replace the lease failed. No
    compiler may emit into its remaining tail. A new lease also resets the staged retry cursor; a temporary miss
    belongs to the caller, not the entire cache. A cleared epoch makes the batch eligible, but reset the bytes,
    fault sites and associated objects only for the chunk being handed out.
  - One lazy shared-MT worker owns a round, including post-fence compaction. It never acknowledges a guest's epoch.
    Keep ST and thread-creation fallback synchronous. Under `recycler_mutex_` exclude a second owner and forbid
    inheriting an active round at fork. Reset the idle thread and condition variable in the child; never join a
    vanished parent thread. Join before reaping, destruction and exec, without compiler, table or lease locks.
    Only final teardown may stop a migration early; the reaper drops both banks in that case.
  - The same worker writes to the code buffer's next huge pages (`prepare_code_pages`), since the kernel can take over 100 ms to make one. It does that with
    no lock and without `recycler_busy_`, so neither a compile nor a fork waits for it, and only through an atomic that keeps the byte: a compiler
    may own the page already. Never populate with `madvise` there. ST code and a JIT that doesn't recycle still meet the pages themselves.
  - Each slice locks the core compiler before the table, then the lease if needed. A serialized compiler must not
    span a bank flip or a moved edge slot. Give table, compiler and lease waiters a turn outside all three locks. Recheck
    each candidate under the table lock; invalidation or retranslation may have replaced it. While the batch is
    out of the sealed list and not yet draining, `recycling_now_` makes a failed lease wait rather than renew.
    A slice is a maximum: between steps of 10 to 20 us the round asks `table_wanted()` and lets go as soon as anyone waits, then
    `yield_to_table_waiters` lets those threads go first. So a wait must be counted from its first failed try: take the
    table with `lock_table` or `lock_table_shared`, the leases with `lock_leases`, never with a plain lock on a path that guest threads
    run. A hold must do at least one step, or steady demand stops the round.
    `jit_cache_worker` (in `jit_mt_publication`) exercises handoff, both sides of the generation fence, a late
    compiler, reset on lease, a staged retry cursor and worker lifetime across fork and shutdown.
  `jit_generations` covers it (1 MiB budget, threads in syscalls, nested calls, code changes, signals, a fork); for more pressure run the
  `--filter jit` set with `BIFROST_JIT_CACHE_MB=1`.
- When recycling is blocked (a thread stays in generated frames past `kDrainPatience`, or nothing is sealed) or the instance does not
  recycle, a full code cache is replaced as a whole: `Emulator::renew_jit` makes a fresh `FrostJIT` current and retires the old one, which
  the reaper releases under the same rule (`Runtime/CodeCache/Generations.hpp` has the protocol). The object outlives its release because generated
  code addresses its members. A helper that generated code calls finds its instance with
  `FrostJIT::running(emu)`, never `emu.current_jit()`, and a loop that dispatches blocks must follow the current
  instance (`jit_call_helper` retargets). Never block for long inside generated frames: that holds up recycling and pins a generation.
- C++ enters generated code only through `call_block` (or `run_block`), never by calling a block's `fn`. Under chain-skip the entry setup
  (saved registers, frame, return ring, RBX, `jit_emu`, R10) exists once per JIT, in front of its first block (`enter_`), and blocks start with their body.
  A JIT without cold stubs, one that had compiled before it got them, and every recording give each block its own setup; `install_cached`
  drops the recorded one where `enter_` exists. Within one JIT the two kinds never mix.
- Under chain-skip, Lean exits leave RDI/RSI undefined: every chain target must enter past the
  setup's `lea rbx` and emulator store (`chain_entry`), and code on the way (MT chain slot, IBL
  probe) addresses the CPU through RBX. A new chain target or edge stub
  that needs RDI/RSI must load them itself.
- Generated code reads the `ExecutionContext*` from `CPU::jit_emu` (`emit_load_emu`); the entry
  setup stores it (`emit_store_emu`) and a chain edge keeps it because the CPU is the same. Do not
  put it back in a frame slot: the 32 KiB chain-skip frame made that a page away from the rest of
  each native call's stack.
- The persistent cache (`Runtime/DiskCache/CacheRecording.cpp`) reuses Lean bytes in later processes. An emitter
  that embeds a host address emits it as imm64 and calls `note_host_reloc` right after; a guest PC goes
  through the imm64 form when `wide_guest_pc` says so. A relocated field is eight bytes, except a stub's rel32 and the 48-bit PC of a
  `StateRecord` (`reloc_bytes`); self-loop blocks are not recorded.
  A record compiled without gates has `kUnguarded`. `install_cached` takes it only where `access_unguarded` holds for each of its
  instructions, and otherwise compiles the block without asking the recorder for another record.
  Replay may substitute only the block's own low PC bits. Compile-time guest reads use
  `fetch_address` (the proof compile shifts PCs). Undeclared host addresses make blocks unrecordable (they are caught,
  not reused), so a missing declaration shows as `host-address` in `[JIT] disk cache unrecordable:`.
  Only extend `typed_shape` when neither instruction selection nor unlabelled bytes depend on the shifted
  PC or code base. Label guest PC fields at their emitters, never by value alone. Unknowns must retain
  the second compile. Recording keeps ADR/ADRP and link addresses as `GUEST_PC_IMM`: never fold or
  rematerialize that value as an ordinary immediate. The block's guest PC and backing-file offset must
  agree in their low 12 bits on both record and install, so an ADRP delta is unchanged after remapping.
  Compare the entire candidate with an independent shifted compile in verify mode;
  rerun `jit_disk_cache` at both guest placements and check `typed_mismatches=0`.
  A new per-block side table needs the install path to fill it too (`install_cached`).
- The persistent cache's cleanup (`PersistentCache::clean_up`, at every open) deletes other applications' directories, so it is strict:
  only `<app>/<32 hex digits>` directories whose every file is in `is_cache_file`, and only with the directory and its files locked
  exclusively. A process holds its directory shared (`dir_fd_`) for life. A new kind of cache file must be added to `is_cache_file`, or
  directories with one are never cleaned up or counted. Opening sets the directory's time, which is its last use. The file header names
  the build, since one build has several fingerprints.
- Only the recorder thread (`Runtime/DiskCache/CacheRecorder.cpp`) compiles with `recording_`, with its own FrostJIT and beside running guest
  threads. While it does it must take no Memory lock (a forking thread may hold it and waits for the recorder) and must read guest code
  through `fetch_code`/`read_code`, never in place: another thread may unmap it. It asks the `ExecutionContext` questions, so
  a context's owner calls `CacheRecorder::detach(*this)` before any of its members goes away (`~Emulator`, `CPU::Impl`);
  `~FrostJIT` runs after some of them are gone.
- `cpu.pc` is not maintained across a patched chain edge (`defer_pc_store`: every chain-skip layout). A static exit
  stores it after its slot, so only the paths that leave generated code write it, and inside a chained block it holds an
  older block's PC. An indirect exit does the same: its store comes after the return ring and the table lookup, on the miss, and a return landing's
  cold exit has a store of its own, as has the ring's last pair (pc -1, `stop_return`). Code that needs it current must not assume the block start: an exit or helper call site sets it
  itself, and a block that calls out of generated code publishes a chain entry that stores its start PC first
  (`chain_entry_pc_off_`). `emit_call_abs` and `emit_call_rel32_placeholder` set `block_calls_out_`; a new way of
  calling out (a raw `call`, a tail jump to C++) must set it too. One recording exception: a recoverable fault exit
  writes its relocated instruction PC before `jit_fault_step` and always leaves the frame. Without an inline entry PC
  store it restores the previous `block_calls_out_`, never cancelling another helper's requirement.
  The op list at the chain entry only chooses between the
  inline store and the stub after the block. Anything emitted between an exit's `mov eax, pc` and its frame return must
  keep RAX: it is the block function's return value. A new chain target that reads `cpu.pc` stores its own PC first.
- A pinned register's update runs in its pin only for the exact adjacent shape `scan_pin_inplace` accepts (OP, an optional fused
  ZEXT 32, STORE_REG to the same register, the LOAD_REG's value not read after the OP). `compile_block_ops` compiles a patched
  `IRInst` with `dest = src1 = a`, so the emitters' `dest == src1` forms must keep the result in `src1`'s register: the `ADD`
  path's dead-`src2` reuse is skipped for `dest == src1`. Widen the shape (an op between, a later write) only with the fault and
  exit argument: the pin must not change before the end of the guest instruction. Never alias a vreg to a pin's register: the
  allocator keeps `reg_vreg_[vreg_home_[v]] == v`. `jit_pin_inplace` covers it; `BIFROST_NO_PIN_INPLACE=1` turns it off.
- A helper or interpreter call can drop a pin, and the next op on that register works in another host register. Read a register through
  its mapping, or call `finish_pin_dest` first; `arch_pin_[a]` alone does not say where its value is.
- Readers name a pinned register instead of a copy (`scan_pin_reads`) only when its emitter never moves the operand to a fixed register and reuses
  its register only for a dead scratch vreg (`> 32`) or `dest == src1`. The BMI2 variable-shift form can read a pinned count without moving it; the CL
  fallback and variable rotates still need their copy. No write of the register may sit between the producer and the last reader.
  An op compiled with a pinned destination (`scan_pin_dests`, `pin_dest_active_`) may not fault after writing
  it: a load's software-check tail keeps `page` as its scratch, never the pin. `dest == 0` means x0 there, so an emitter that takes `dest == 0` as "no
  result" must check `pin_dest_active_`. A written-first register is pinned for its fault-visible old value: do not drop its preload.
- A loop's pins past R12-R15 (RSI, RDI: `PIN_REGS`, `NUM_SAVED_PIN_REGS`) are lost to any C call, so `loop_allows_extra_pins`
  admits only plain integer ops and loads and stores that `compile_guarded_mem` takes (its cold paths preserve every register
  or end the block), and the picker takes them only while every temporary still fits. Add an op to that list only if its
  emitter never calls out and returns, never flushes `ALLOC_CALLER_SAVED_MASK` and never uses RSI or RDI as scratch.
  `jit_extra_pins` covers it; `BIFROST_NO_EXTRA_PINS=1` turns off all pins past four.
  After six pins, `select_arch_pins` admits only read-only values in R9/R11/R8. Keep its narrower op list free of calls,
  memory stores, mid-block exits and fixed uses of those registers. Leave three scratch registers, four for an offset or tagged load.
- No self-loop back-edge (`BRCOND` through `flush_all_vregs_but_pins`, `BRCOND_ZERO`, `BRCOND_BIT`) stores the loop pins
  back to memory, so inside the body a pin can be ahead of `cpu.regs[]` although it is mapped clean. The body must read a pin
  through its mapping: the preload raises `max_vreg_`, because `load_vreg_to_reg` and `store_reg_to_vreg` trust
  `vreg_home_[v]` only for `v <= max_vreg_`. Exits taken before a pin's rewrite store every mapped architectural
  register, not only dirty ones (`emit_memory_fault_exit`, `emit_fp_interp_step`); keep that for any new mid-block exit.
  `jit_selfloop_pins` and `jit_fp_ldst_cache` cover both.
- Use `GprScope` for temporary GPR reservations. Allocation, eviction, relocation and
  register-passing hints must respect `unavailable_gprs()`. Reserve scratch before a branch
  if allocation can move a live value that both paths need.
- `scan_result_constraints` records fixed GPR clobbers by IR position. Keep each mask shared with
  the emitter. Only pass a result vreg to `alloc_reg` or `alloc_reg_excluding` for a definition.
  `prefer_result_home` can redirect a dying input only when the emitter can write another register
  without an extra copy. Respect exclusions, pins and register passing. An absent prediction never
  authorizes skipping a flush. Grouped FP emission goes through `profile_ir` once per successful
  group, even when the allocation or sampling profiler is on.
- `fp_load_`, `lazy_load_` and `scaled_add_` are Lean pre-scan requests (the per-op tables live in `Compiler/LeanPrescan.hpp`, which `FrostJIT`
  inherits privately; the scans are in `LeanPrescan.cpp`, and `plan_block_ops` runs them in the order they need); `zext32_fused_` and `sext_load_` come from `scan_result_constraints`. Every `LOAD_MEM`
  emitter honours `sext_load_requested` and sets `sext_load_done_`: a load into a pin (`scan_pin_dests`) skips its `SEXT`
  (`jit_pin_inplace_software_guard` covers the paths without fault sites). A lazy
  `LOAD_REG` and an unshifted `SHL` result exist for one op only: `ensure_vreg` and the compile loop materialize a lazy
  load for any reader but the `SUBS` it was left for, and the loop and the ALU emitter materialize the shift for anything
  but the `ADD` that scales it. A new emitter for `ADD` or `SUBS`, or one that reads a source through `vreg_home_`
  directly, must call `materialize_scaled()` / `materialize_lazy_load()` first.
- `make_standalone_jit` selects guest SVC exits before translation. Dispatch SVC with
  `emit_call_interp` at block end so the guest owns x8 and the full immediate, including at PC zero.
  `frost_cpu_api` covers trap PC, resume, thread pointers and both execution engines.
- In Bifrost a non-thunk SVC leaves its block with `cpu.jit_svc_pc` set and C++ runs it (`run_pending_svc`, which
  clears the field first because `clone` copies the CPU). Anything else that enters a block (`call_block`)
  and then reads `cpu.pc` must run a pending SVC before executing at that pc. Thunk SVCs (`x8 == 0x1000`)
  stay inline.
