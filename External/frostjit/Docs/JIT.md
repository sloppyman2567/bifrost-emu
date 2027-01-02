# JIT guide

FrostJIT translates AArch64 code to x86-64 as it runs. It is on by default and requires SSE4.1
and FMA3 (with AVX enabled by the host OS). Use `--no-jit` to run only the reference interpreter.
The JIT and the reference interpreter reach the host only through `Runtime/Host/ExecutionContext.hpp`.
Bifrost's `Emulator` implements it with Linux and Android behaviour; the standalone CPU library's
`frost::CPU` implements it with an address space and per-vCPU exits (see
[Standalone CPU library](#standalone-cpu-library)).

Start here for the translation pipeline. Use the [FrostJIT source contracts](../Source/FrostJIT/AGENTS.md)
when changing an emitter or runtime path, and the [decoder contracts](../Source/Interpreter/AGENTS.md)
when changing shared instruction semantics. Profiling switches and benchmarks run through a host (Bifrost's `Docs/Development/PROFILING.md`
and `PERFORMANCE.md`); the [JIT history](archive/JIT-history.md) keeps traces, measurements and rejected approaches.
The [older guide](archive/JIT-guide-2.0.0-beta.3.md) is a historical reference, not the current contract.

## Overview

### Tiers

| Tier | Gets | Switch |
|---|---|---|
| [Quick start](#quick-start) | new blocks it covers | `BIFROST_QUICK_START`, on by default |
| [Lean](#lean-first-carry-when-hot) | new blocks quick start doesn't cover, or all of them while it's off | always there |
| [Carry](#lean-first-carry-when-hot) | blocks that have run often | `BIFROST_CARRY`, on by default |
| [Regions](#regions-experimental-off-by-default) | hot paths of Carry blocks | `BIFROST_REGIONS=1`, off by default |

A block starts in quick start or in Lean, so it passes through three tiers at most.

### Translation path

The [block compiler](../Source/FrostJIT/Compiler/BlockCompiler.cpp) fetches guest instructions,
uses the shared decoder to build typed IR, optimizes it, validates it when requested, and plans
the stack frame and register caches before emitting x86-64. The runtime publishes the result and
links eligible exits directly to already compiled blocks. Lean, Carry and regions all go this way; quick start
writes x86 straight from the decoded instructions. In the table, each row names
the source directory and the files to start with.

| Step | Source, relative to `Source/` |
|---|---|
| Shared decode and reference execution | `Interpreter/Decoder/`, `Interpreter/Core/`, `Interpreter/FloatSIMD/` |
| Build and optimize IR | `FrostJIT/IR/`: `Ops.def` (every op and what the passes may assume about it), `Translate/`, `IR.hpp`, `Factories.hpp`, `Passes/` |
| Plan a block and its exits | `FrostJIT/Compiler/`: `BlockCompiler.cpp` (the order of the stages), `BlockFormation.cpp`, `BlockFrame.cpp`, `BlockPrologue.cpp`, `LeanPrescan.cpp`, `BlockEpilogue.cpp`, `SideExit.cpp`, `BlockAnalysis.cpp`; `QuickStart.cpp` does all of it for the new blocks quick start takes |
| Allocate registers and emit x86-64 | `FrostJIT/RegisterAlloc/`, `FrostJIT/CodeGen/`, `FrostJIT/Backend/X86Emitter.cpp` |
| Profile and promote hot blocks | `FrostJIT/Carry/`: `HotSide.cpp` (promotion, exit counts, regions), `CarryProfile.hpp` (the counts and limits), `HotLoop.hpp` (short loops); `LoopReport.cpp` only reports |
| Find and run the next block | `FrostJIT/Runtime/Dispatch/`: `Dispatch.cpp`, `DispatchCaches.hpp`, `Preemption.hpp`, `PollPage.hpp` |
| Publish, link, recycle and retire code | `FrostJIT/Runtime/CodeCache/`: `CodeCache.cpp`, `BlockEntry.hpp`, `Compilers.cpp`, `CodeRecycling.cpp` |
| Keep code between launches | `FrostJIT/Runtime/DiskCache/`: `CacheRecorder.cpp`, `CacheRecording.cpp`, `PersistentCache.cpp` |
| Measure | `FrostJIT/Runtime/Profiling/`: `SampleProfile.cpp`, `RuntimeSampler.cpp`, `MemoryStats.cpp` |
| Reach the host, recover from faults, fork | `FrostJIT/Runtime/Host/`: `ExecutionContext.hpp`, `HostHooks.hpp`, `EmulatorBridge.hpp`, `FaultHandler.cpp`, `Fork.cpp` |

A translation can call the interpreter for a supported instruction without native lowering.
Blocks with too many fallbacks can run wholly in the interpreter. Unsupported encodings
must still raise an error, not silently succeed.

## Blocks

### Lean first, Carry when hot

**Lean** takes the new blocks that [quick start](#quick-start) doesn't. A block normally holds up to 32 guest instructions. An eligible
loop back to its own start can grow to twice that limit. Lean already optimizes inside a block.

**Carry** uses the same compiler, with more freedom to follow hot control flow. With Carry
on (the default), quick start blocks and eligible Lean blocks are recompiled after 2,048 entries. A promoted path can
span up to 64 guest instructions and have up to six forward conditional exits; it can also
follow a proven short jump or one direct call with a proven return. It follows the more
common side of a branch if [quick start](#quick-start) counted it. Otherwise the block counts its exits for 1,024 passes and is then
translated again. A branch that leaves early uses a side exit
that restores the guest values as they stood at that branch, not at the end of the block.

`BIFROST_CARRY=0` disables Carry, and with it quick start and regions. `BIFROST_CARRY_AFTER=0` asks for Carry at the first
eligible fresh translation; it doesn't exercise the normal promotion path, so there is no quick start and no region either.
`BIFROST_JIT_BLOCK_LIMIT` overrides the length limits of every tier but quick start. Blocks loaded
from the [disk cache](#persistent-translation-cache) are promoted the same way, after more entries.

Every block ends at an `ISB`, because the program may expect code there that another thread has just written.

### Quick start

Quick start is a step in front of Lean, on by default; `BIFROST_QUICK_START=0` turns it off. A new block goes from the decoded instructions straight to x86, without IR,
optimizer or register allocator (`Compiler/QuickStart.cpp`). It holds up to 64 guest instructions and
keeps registers only to save loads: the guest state is complete wherever the block can be left. A result or flags that are
overwritten before that aren't stored. An operand that is in no register is read from memory by the instruction that uses it. After 2,048 entries (`BIFROST_CARRY_AFTER`) the block is translated
again with Carry, so there is no such code without Carry.

It covers the common integer instructions, loads and stores (also of vector registers, and `LDAR`, `LDAPR` and `LDAPUR`), branches, system calls, the thread
pointer, barriers, scalar floating point and the simplest vector instructions. Another instruction ends the
block, and a block that starts with one is a Lean block. Floating point leaves a NaN result, an unordered compare and a conversion out of
range to the interpreter, through the same exit as a memory fault. Not covered: exclusives and other atomics, `STLR` and `STLUR` (all share the
exclusive monitor), fused multiply-add and the rest of the vector instructions. A block at the start of a native library routine, a recording for the disk
cache and the tracing switches also stay with Lean.

Exits that aren't chained, faults, system calls and the promotion share one tail at the end of the block. It calls a shared stub, with the block's pc
behind the call as data, and EAX says which of them it is.

The count is a word behind the code buffer that belongs to a fixed 64 bytes of code. `-v` shows how many such blocks were made.

A second word counts how often the forward conditional branch at the end of the block was taken. When a block is given Carry, `carry_promote` goes ahead along the
likely side of up to ten quick start blocks and notes what they counted. The Carry block then follows the right side in its first translation, and if all of its
exits are known, it doesn't count them again. `-v` shows those blocks as `known from quick start`. The
[history](archive/JIT-history.md#quick-start-2026-12-25) has the measurements.

### Regions (experimental, off by default)

With `BIFROST_REGIONS=1` a promoted block that a longer path would go on from becomes a path of up to 128 guest instructions.
It goes on through calls (up to 8 deep), their returns, jumps and the usual target of an indirect branch. At a conditional
branch it follows the more common side. It ends where fewer than half of its passes would still be on it, and at a backward
branch, which closes a loop. A function called twice is in it twice.

Quick start gathers what this needs: with regions on, its blocks also vote on the target of the indirect branch at their end. If the counts
cover the block's exits and that branch, its first Carry translation is the region. Otherwise the block is translated with Carry, counts
1,024 more entries, and is translated once more. The passes that reach the indirect branch vote on its target; if fewer than half reach it, the
block stays as it is. The count costs time, so blocks that would gain nothing skip it: those that fewer than 55% of their passes run to
the end, and those whose last indirect branch already showed no usual target.

- **Indirect branches** become one compare with the expected target (`BR_EXPECT`). Any other target leaves
  through a side exit and the usual lookup. A return whose address is a known constant needs no compare.
- **The host return stack** follows the path: a call that stays open puts its pair on, and a return to the block's own caller
  takes one off. That leaves an entry too many in the CPU's return predictor, and later returns go wrong. So in multithreaded code, where
  returns are host returns, a region follows such a return only into a loop that runs long, where the caller hardly ever returns.
- **Constants** that the path writes to guest registers and overwrites later are written only by the exits in between.
- **Load forwarding** also runs in blocks with an atomic instruction, which it otherwise skips.

A region is a copy, so it costs translation time and code cache. `BIFROST_REGION_AFTER=N` changes the
entries a block counts and `BIFROST_REGION_INSTS=N` its length; `-v` counts the regions. The code is in
`Compiler/BlockFormation.cpp`, `Carry/HotSide.cpp` and `Compiler/SideExit.cpp`. The
[history](archive/JIT-history.md#regions-as-an-option-2026-12-24) has the measurements.

### Loop pins

A self-loop can keep selected guest general-purpose registers in fixed host registers
across iterations. Helper calls, exits and allocator pressure limit which registers qualify.
A hot multithreaded scalar loop with an unconditional back edge can also keep its pins
when the repeat profile and actual IR qualify. Back edges still check for interruption.
Eligible untagged multithreaded `CBZ`/`CBNZ` loops fall through to the existing epoch
check and branch straight back when it matches. This keeps the same poll on each
repeat. The entry stop check and the exit's guest state are unchanged.

A short multithreaded loop that runs long holds its body twice, so two passes share one
interruption check, one jump back and one flag save. This is for conditional loops of up to
12 plain integer instructions. The timer ticks that stop loops also show which ones take time:
after two of them hit a loop, its next translation counts passes and entries, and the one after
that gets the second copy if there were 16 or more passes per entry. If not, the loop is counted
again after 8 more ticks, then 32, and so on. Loops found this way also start on a cache line of
their own. `BIFROST_LOOP_COPY_AFTER=N` changes the first number of ticks (0: copy at once), and
`BIFROST_NO_LOOP_COPY=1` turns the copy off. See [HotLoop.hpp](../Source/FrostJIT/Carry/HotLoop.hpp).
A full-width copy between two pins can keep later readers on the destination pin if it
is not rewritten before or during their last use. The guest writes and memory accesses
still happen in order. Exits and faults publish the live pinned values even when their
allocator mappings are marked clean. An instruction that steps the interpreter inside the loop
stores the pins first, because a stop can end the block there. See `Compiler/SideExit.cpp` and the [pinning contracts](../Source/FrostJIT/AGENTS.md).

### Choosing a result register

The [pre-scan](../Source/FrostJIT/Compiler/LeanPrescan.cpp) records where
vector immediates, structure transfers,
float-to-integer conversions, round-away FRINT, ADCS/SBCS,
high multiplies and division can overwrite fixed host registers.
For known vector-only helpers it also records the caller-saved registers.
Live integer results can then use a free callee-saved register across
the call. Helpers that read guest GPRs still get a full writeback.
For a temporary that lives across one of those operations, the allocator
can choose a free register that survives. Three-operand instructions can
also write there directly instead of reusing a dying input.
Pins, explicit operands and register-passing hints take priority.
The actual emitter still checks its scratch needs and can relocate or
spill a value. Blocks with a forward skip use the ordinary choices.

Emitters use nested `GprScope` reservations to protect operands and
scratch registers during allocation. Guarded memory accesses and scalar
FP selects use these scopes. Each scope restores the previous reservations
on exit. Loop pins have a separate lifetime.

### Register passing

A chained exit can pass clean guest register values to its successor in host registers.
Ordinary blocks can fill missing values with a partial-entry stub. A self-loop can also
accept values directly into its fixed pins when the edge supplies every advertised pin
in the expected host register. Otherwise it loads all pins from CPU state. Both entries
load any pins outside the layout and run the same stop check before the loop body.
The layout must agree with the guest registers saved in the CPU state. A pin or pending
write can be newer than that saved state and must be committed at the correct exit.
Use `BIFROST_NO_REG_PASS=1` to isolate this path. See
[RegisterPassing.cpp](../Source/FrostJIT/Compiler/RegisterPassing.cpp).
A terminal CBZ/CBNZ or TBZ/TBNZ can release a temporary in RAX after
its final test, including at a loop back edge. Earlier exits use their
own snapshots. RAX holds the next PC and cannot pass a guest value.

## Guest state and memory

Inside generated code, not every guest value is in its canonical CPU slot. NZCV can stay
in host flags, vectors in XMM registers and the saved guest PC can lag behind a chain.
An exit, helper or fault that can observe state must receive the right values at its own
guest instruction boundary. Preserve that contract before folding a write or moving it
past a branch or memory operation. In eligible Carry blocks a register write that
a later write replaces can stay in a temporary, even across a conditional select.
This also works across a direct call or return that Carry follows inside
the block; nothing leaves the block at such an edge. A side exit or a faulting load
(including LDAR) publishes the value at that instruction. Carry limits
longer extensions when the last recovery point needs many registers.
A real call out to a helper ends the path.

### Registered native memory faults

Native memory accesses use the guest window. Where data tags are ignored, accesses normalize a copy
of the address and retain the required bounds and page checks. A tagged address always fails the bounds
check, so a host that expects few of them can set `Memory::set_late_tag_strip`: the hot path then checks
the address as it is, and the cold path strips the tag, checks again and returns to the access. Bifrost
sets it for Android apps. Without it the tag goes first, and a loop keeps the bit count for that in a spare
register. Either way an access to the same address right after a checked one reuses its normalized copy.

Most plain accesses skip that check altogether in the shared JIT: in Linux programs that don't use tagged addresses, and in hosts that
strip tags late, which includes Android apps. A bad address then faults on the host, and the interpreter replays the access. An access that
meets a tagged address is compiled again with its check. This is a fast path, not a sandbox boundary: a wild address can reach
host memory beyond the guest's.

Pages tracked through userfaultfd can be missing in ways host protection alone can't express. The host's own userfaultfd covers
them, so unchecked accesses fault there too. Where the host doesn't offer one, every access keeps its check. A guarded scalar S/D store can write its cached XMM lane
straight to memory without staging the bits in a general-purpose register. The guard,
access width and registered recovery site stay the same.
See [Memory.cpp](../Source/FrostJIT/CodeGen/Integer/Memory.cpp).

[FaultHandler.cpp](../Source/FrostJIT/Runtime/Host/FaultHandler.cpp) uses registered fault
sites to reach recovery code for the exact instruction. Recovery restores guest state and
steps that instruction in the interpreter. A faster guard or addressing form must not
change which access faults or which state the guest sees.

### Guest memory barriers

Atomics and exclusive accesses must preserve order and the shared reservation protocol
even when they run entirely in generated code. `DMB LD` and `DMB ST` need no host
instruction; full `DMB` and `DSB` use a locked x86 operation. Both remain barriers in the IR.
Arm also keeps a load-acquire (`LDAR`) behind an earlier store-release, while x86 lets a load pass a store. So `STLR`
has a locked instruction after its store: the one that unlocks its bucket. `jit_memory_order` checks it.
Guarded LDAR checks alignment directly in the low address byte before
the memory check. Misaligned loads still go to the interpreter.

An LDXR, STXR and CBNZ loop that sets bits, adds, subtracts or swaps is compiled as one operation under one
lock of the reservation bucket: `lock xadd`, `xchg`, or a `lock cmpxchg` loop for bits. LDAXR and STLXR count too, since the
locked write keeps the order they ask for. It writes even when the bits are already set: after a `DMB ST`, a CPU that then clears
them must see the stores before the barrier. Other loops, such as a compare and swap, keep the full sequence.

LDXP and STXP follow the same protocol. A pair of W registers is one 8-byte access. A pair of X registers is
stored with one `lock cmpxchg16b`. The interpreter steps a store to a misaligned address, and every such store
on a CPU without that instruction.

### Integer arithmetic

When BMI2 is available, a nonzero immediate rotate that writes a different host
register uses one `RORX` instead of a copy and a rotate. In-place and zero-count
rotates keep their old form. `BIFROST_NO_RORX=1` restores the copy and rotate.
An AND with a zero-extended 32-bit immediate can use a 32-bit host AND
even for an X result. This does not change width-sensitive flag setting.
Bitfield lowering uses small immediates for low-field masks when they fit.
BMI2 variable shifts read the count directly and leave comparison flags
live. The CL fallback saves guest flags first. Bitfield extracts can
save flags without evicting the registers that hold their inputs.
After a compare or test, a `B.EQ` or `B.NE` often settles all four flags, as equal operands do. They are
then stored as one constant.
When NZCV is in memory, integer and FP selects, branches and conditional
compares can test the stored bits directly. HI needs both the inverted
carry bit and the zero bit clear. LS needs either bit set.
Conditional selects can use live host flags directly, including unsigned HI and LS
after an addition. A direct unguarded load or store of an integer or a Q register can keep
those flags for a nearby select or branch, also when it moves its pointer. Its fault exit
recomputes them from the compare's inputs, or a copy is saved first when those are gone. A loop that starts with a load or store
does the same for the flags of the pass before, if a counter tells it which pass it is in.
Float and vector code overwrites the host's flags. A loop with such code between its compare and its branch compares again at the branch, and saves
the flags only where it leaves.
See [the integer emitters](../Source/FrostJIT/CodeGen/Integer/) and the source contracts
for the supported paths.

### Host-native memcpy, memmove, memset and inflate

For recognized guest routines, the runtime can use the host implementation for copies or
fills of at least 1 KiB. It falls back to the guest routine when addresses fail validation
or a `memcpy` overlaps. zlib's `inflate` can take the same way out, without a size check: the
host does the whole call on the guest's stream or declines it. `BIFROST_NO_NATIVE_LIBC=1`
disables both. The host finds the routines (`Source/System/Core/NativeLibc.hpp` here, Bifrost's
`NativeLibc.cpp` and `Inflate/NativeInflate.cpp`).

### Free Bionic mutexes

A block that starts Bionic's `pthread_mutex_lock` or `pthread_mutex_unlock` begins with a few instructions that take or release a mutex
nobody else holds or waits for, and return like the routine's RET. Anything else (a taken or contended mutex, a second lock by its owner,
priority inheritance, an address that faults) leaves the mutex as it was and runs the guest's code. The host registers the two functions
only in builds of Bionic whose code it knows, and only while that code is in memory unchanged, so a program's hook still runs.
Bifrost's `BIFROST_NO_NATIVE_MUTEX=1` leaves them to the guest, and so does `BIFROST_NO_NATIVE_LIBC=1`. See [NativeMutex.cpp](../Source/FrostJIT/CodeGen/Native/NativeMutex.cpp).

### Bionic's sincosf

A block that starts Bionic's `sincosf` begins with the call itself for an angle between 2^-12 and 120, positive or negative, and returns like the
routine's RET. It does the operations of Bionic's code in the same order, each fused or not as there, so the results have the same bits. Other
angles, a rounding mode other than to nearest and an address that faults run the guest's code, and so does a processor without FMA3. The host
registers it only in builds of Bionic whose code it knows. `BIFROST_NO_NATIVE_LIBC=1` leaves it to the guest. See
[NativeSinCos.cpp](../Source/FrostJIT/CodeGen/Native/NativeSinCos.cpp).

## Floating point and SIMD

The vector allocator and SIMD dispatcher share `InstructionEffects`.
Vector logic, MOVI/MVNI, immediate ORR/BIC and inline LD2–LD4/ST2–ST4
declare which guest vectors they read and write, which host registers they
borrow and whether they overwrite flags. The dispatcher applies the scratch
mask after the memory guard. Cached ORR/BIC keeps the comparison flags live.
Its memory path saves live flags before the integer operation.
A constant takes no register when it is defined. The instruction that reads it uses it as an x86
immediate if it can, and otherwise the allocator loads it there.
Long constants, such as the addresses an ADRP makes, are shared: every reader of the same value in a block uses the first register that holds it.
Before a vector immediate borrows a GPR, the allocator can move a dirty
temporary to a free register for a nearby integer reader. It leaves
constants to rematerialization and keeps the spill path under pressure.
Other emitters still manage their own integer scratch registers and flags.

The vector cache keeps values in XMM registers within a block where supported. Nearly all vector instructions work on them there. The
rest (some saturating, 64-bit and across-lanes forms) first store the cached vectors to memory. It writes back
whole guest vectors, including zeroed upper lanes for narrow results where Arm requires it.
Common operations lower inline; other forms use a helper or an interpreter step. Preserve
aliasing, NaNs, signed zero, the operation's FPCR and FPSR behavior, and the state a fallback can see.
In a loop, a helper or interpreter step first stores every cached vector the loop writes:
a value written later in the body can still be pending from the previous pass.
A stop request can end the block at such a step, so the optimizer keeps a store to a guest register that
is overwritten only after a vector instruction.
While guest code runs, the host's MXCSR holds the guest's rounding mode and flush-to-zero bit
([HostFloat.hpp](../Source/System/Core/HostFloat.hpp)); host code gets the default back.
Native arithmetic does not set the FPSR exception flags or raise FP traps.
When a cached packed FADD, FSUB, FMUL or FDIV gives a NaN, a cold path corrects the sign x86 puts on a new NaN
and carries on. With FPCR.DN set, or two NaN operands of which the second is signalling, the interpreter steps the
instruction. FMLA and FMLS have a repair of their own, which works out all lanes again and picks the NaN in Arm's order; a signalling NaN
or FPCR.DN goes to the interpreter, as does any NaN in the other packed operations. Most packed arithmetic shares its test with
its neighbours, as described below for scalars.
Both are shared by the whole JIT. A block only carries a call and, for the step, a [record](../Source/FrostJIT/Compiler/StateRecord.hpp) of which
host register holds which guest register.
The [source contracts](../Source/FrostJIT/AGENTS.md) cover the differences and tests.
Scalar lane moves can extract an element in XMM registers and clear all remaining
bits. Single-register LD1 and ST1 handle either 64-bit lane inline, preserving the
other lane and updating the base only after a successful access.
For LD1 and ST1 lists of two to four Q registers, the guarded emitter checks
the full span before the first transfer. It reuses the checked address for
each vector and keeps unrelated host registers live. If the check fails,
the interpreter runs the whole instruction with the original base.
The inline LD2–LD4 and ST2–ST4 emitters reserve only the address and
shuffle-mask registers after the check. A single packed FMA keeps live
integer registers when saving NZCV, including across a NaN fallback.
Indexed packed FMA takes the old accumulator directly from its pin.
Scalar arithmetic is compiled in runs of up to eight operations with one NaN test. A NaN goes on into every result computed from
it, so only the results that nothing in the run used are tested, two at a time. If one is a NaN, the interpreter repeats the
whole run from the values before it; a register the run read and then overwrote is kept in XMM1 or XMM2 for that. Guest loads and
stores may stand inside a run, unless they store one of its results or load a register it used. If one faults, its exit repeats the
operations before it, so a signal handler sees Arm's values. Each result goes
straight into its register when the bits above an operand are known to be zero. Packed FADD, FSUB, FMUL, FDIV, FMLA and FMLS on Q
registers, and moves between them, form such runs too. If one of those finds a NaN, a cold path puts the old values back and does the operations again
one by one, each with its own test and repair, since games often leave a NaN in a lane they don't use. See
[FloatRuns.cpp](../Source/FrostJIT/CodeGen/FloatSIMD/FloatRuns.cpp).
An FCMP followed by selects keeps the host's own compare flags until the last of them. FCSEL blends with a mask made from
the compare's operands, CSEL is one conditional move, and NZCV is stored only if something later can see it
([CompareSelect.cpp](../Source/FrostJIT/CodeGen/FloatSIMD/CompareSelect.cpp)).
Loads of one S or D register, or of a pair, go straight into XMM registers.
By-element operations and blocks without runs do one operation at a time. There, a scalar FMA, FADD, FSUB, FMUL or FDIV that updates one register does it in place when the bits
above the value are zero. An earlier scalar operation in the block shows that, or in a loop the
previous pass. For a loop's first pass the entry checks the bits. If a vector is left there, the
block is translated again and copies the result on every pass. A NaN exit restores the old value
before the interpreter reads it.
Signed integer-to-float conversions read a GPR in place. Scalar SIMD
inputs and unsigned W inputs use an allocated temporary, which can also
hold the scale after conversion. These paths preserve host flags.
Unsigned 64-bit conversions reserve two available registers before testing
the high bit. Both paths join with the result in XMM0 before scaling.
A signed fixed-point result can go directly into a full vector pin with
the upper lanes cleared.


## Multithreaded code

A single-threaded JIT can patch jumps to chain blocks. On the first transition to concurrent
execution it retires those translations. From then on one thing in published code still changes: where
an exit's jump goes. The JIT writes the jump's 4-byte offset in one store, which x86 allows while other
CPUs run it. Retirement sends the jumps back to their own exits, and backward edges
and indirect dispatch poll for interruption so guest threads can return to the runtime.
Single-threaded code reads a page next to the code on patched backward edges and self-loops, and
ignores the value. A queued host signal or `frost::CPU::stop()` takes away the page's read
permission; the next read faults, and the fault handler sends the loop to its normal exit. Where
no fault handler is installed, single-threaded code polls the counter too.
See [PollPage.hpp](../Source/FrostJIT/Runtime/Dispatch/PollPage.hpp).
An indirect branch looks up its target in the current thread's table. The slot comes from the low PC
bits with the next higher ones folded in, so that the same offset in two libraries gets two slots. The full guest
address is compared before chaining.
Inside a nested call the CPU points at an empty table instead, so the return reaches its caller.

In multithreaded code a guest call is also a host call. The block pushes the guest return address and calls the
next block; a `RET` to that address leaves through a host `ret`, which the CPU predicts well. A `RET` to
any other address uses the table. The addresses sit in a small ring in the frame, so deep recursion
only loses the oldest ones. See [ReturnRing.cpp](../Source/FrostJIT/CodeGen/Integer/ReturnRing.cpp).

Generated code finds guest state through RBX, which points 128 bytes into the `CPU` struct. The fields
that blocks use most sit in the first 256 bytes, where x86 needs a 1-byte offset instead of 4. x29 and x30
are among them, so they come before x26-x28 in memory ([GuestRegs.hpp](../Source/System/Core/GuestRegs.hpp)).

### Several compilers at once

Guest threads can translate in separate compiler instances and code chunks, then publish
through the core's shared tables. Threads requesting the same block wait for the in-flight translation.
Verification serializes translation, as does `BIFROST_JIT_COMPILERS=1`.
See [Compilers.cpp](../Source/FrostJIT/Runtime/CodeCache/Compilers.cpp).

## The code cache

### A full cache

The in-memory code budget defaults to 512 MiB (`BIFROST_JIT_CACHE_MB`). Guest code and mapping
changes invalidate affected blocks; recording a retirement doesn't immediately free the bytes.
The shared JIT recycles old sealed 256 KiB chunks only after threads are clear of generated
frames that could still use them. If recycling can't proceed, it can replace the JIT and
reap the old instance later. Each retirement uses the same locked lookup to inspect
and remove a block. A thread of its own does this work in small steps and gives way as soon as
a thread that translates waits for one of its locks. It also writes to the cache's next huge pages before a compiler needs them, because the kernel
can take over 100 ms to make one when memory is fragmented. See [CodeCache.cpp](../Source/FrostJIT/Runtime/CodeCache/CodeCache.cpp)
and [CodeRecycling.cpp](../Source/FrostJIT/Runtime/CodeCache/CodeRecycling.cpp).

### Code published through shared mappings

A runtime can write a function at one guest address and execute it at another.
For shared file mappings, Bifrost follows cache maintenance, protection changes
and discards to executable views of the same file bytes. A line flush covers
only that line in each view. Private mappings keep their own translations.
The standalone library uses the same lookup for writes and explicit invalidation.
The lookup runs when publishing code and changing mappings. Ordinary generated
loads and stores keep their existing paths.

### Persistent translation cache

The separate disk cache is off by default (`--jit-disk-cache` opts in).
It saves file-backed **Lean** translations, not Carry code, and no block that loops to itself.

A thread that finds no record compiles the block as if there were no cache, usually with quick start, and leaves its address for the recorder.
The [recorder](../Source/FrostJIT/Runtime/DiskCache/CacheRecorder.cpp) is one thread at the lowest priority with a small FrostJIT of
its own whose code never runs. It compiles the block again in a form that can move, proves that every address field can be
relocated, and appends the record. What is still queued when the program exits is left for the next run.

A record uses the shared cold code like any other block. It names each piece by number, and the process that loads it points
the calls at its own copy. A record whose memory accesses have no page checks is only loaded where a compile would leave
them out too.

A later process checks the file identity, guest instructions and dependencies before it publishes a record, on whichever
thread needs the block. The file holds its records in about the order the program first ran them in, so that thread also loads
the ones that follow (`load_ahead`): none at first, then twice as many each time the program goes on where the last group
ended, up to 32. A loaded block is slower than an ordinary one, so it counts its entries and is compiled again with
Carry after 5,120 of them. A positive `BIFROST_CARRY_AFTER` overrides that; `=0` leaves loaded blocks Lean.

Each application has a budget (`BIFROST_JIT_DISK_CACHE_MB`, 1 GB by default), and all of them together stay within
`BIFROST_JIT_DISK_CACHE_TOTAL_KB` (8 GiB by default, 64 GiB at most), which bounds a larger budget too. Processes that share
a cache must agree on it: a host takes it from its config file (`[jit] disk_cache_total` in Bifrost's).
Every process that opens the cache cleans up for all of them: what another build stored goes a week after its last use,
then the longest unused go until the rest fits. A cache that a process has open is left alone.

`--jit-disk-cache=verify` checks records against another compile at a shifted address; it is not the interpreter replay
switch. See [CacheRecording.cpp](../Source/FrostJIT/Runtime/DiskCache/CacheRecording.cpp) and Bifrost's cold and warm procedure
(`Docs/Development/PROFILING.md`).

## Standalone CPU library

FrostJIT and the reference interpreter can be used without Bifrost's Linux process, syscalls,
loader, graphics or audio. The build rules are in `frostjit.mk`: this folder's `Makefile` includes it, and so does a
host's (Bifrost's, from `External/frostjit/`). `make frostlib` builds `<build dir>/libfrostjit.a`; `make lib-frost`
also copies it to `./libfrostjit.a`. Link it with `-pthread -ldl`. The API test is
`make test-frost-cpu` (`Tests/Unit/frost_cpu_api.cpp`), linked against `libfrostjit.a` only, in both chain layouts.

The library includes no host header: `make core-include-check` compiles its sources with only this folder's `Include/`
and `Source/` on the include path. It reaches its host through `ExecutionContext` and
four link-time hooks in `Runtime/Host/HostHooks.hpp`, which `Source/FrostCPU/` defines for the standalone build. Its switches
are in `Source/System/Core/CoreDebugFlags.hpp`.

`frost-run` (`Tests/FrostRun/`, `make frost-run`) runs a static AArch64 Linux program on the library alone, using only the
public API: an ELF loader, the initial stack, threads, futexes, anonymous memory and console output. `make test-frost-run`
runs the JIT fixtures on it with the JIT and with `--no-jit`. Fixtures that need a signal delivered
to their own handler, fork, timers or glibc are listed in `Scripts/Testing/test_frost_run.sh` and still run only under
`bifrost-emu`. frost-run pauses every thread for `mmap`, `munmap`, `mprotect` and new threads, as the API requires, so the
fixtures don't race code invalidation against running threads there. `bifrost-emu` covers that.
`frost::linux_hwcap()` in `FrostCPU.hpp` is the AT_HWCAP both runners report. It names AES, PMULL, SHA1 and SHA2 only when the
host has AES-NI with PCLMULQDQ, or SHA-NI: without those a program's own code is faster than the emulated instruction.

The public C++ API is `Include/FrostJIT/FrostCPU.hpp` (`frost::CPU`), with a C API in
`Include/FrostJIT/frost_cpu.h`. A `frost::CPU` owns one vCPU. Siblings share a reference-counted
address space containing guest memory and one FrostJIT instance. The first `create_vcpu()`
retires single-threaded translations before either CPU resumes. The shared cache uses the
existing multithreaded mode, including the epoch ticker and an RWX code buffer. If the host
denies that transition, execution falls back to the interpreter.

- `map` creates zeroed pages and `map_shared` maps a host fd into a vacant guest range.
  Host writes and explicit invalidation follow executable aliases by file identity and offset.
  A host write or mapping change clears outstanding exclusive reservations at the next entry.
  See [Embedding](EMBEDDING.md#sharing-memory-between-vcpus) for threading and pointer lifetimes.
- `run()` executes until an event or `stop()`, using FrostJIT. `run(budget)` and `step()` execute
  in the reference interpreter for an exact instruction count; `run(0)` is `run()`. `stop()` can
  be called from another thread and makes a running `run()` return `Stopped` soon after, even
  inside a loop; a `stop()` before `run()` starts is dropped.
- `ExitReason` reports `None`, `Stopped`, `BudgetExpired`, `SupervisorCall`, `Breakpoint`,
  `MemoryFault`, `IllegalInstruction` and `Halt`. Read `fault_address()` on a memory fault.
  SVC and HLT advance PC by four. BRK leaves PC at the breakpoint. Read `trap_immediate()`
  (C `frost_cpu_trap_immediate`) for the 16-bit operand before resuming.
- Standalone SVC blocks end with an interpreter step for the trap. All x8 values belong to
  the guest. The Bifrost pending syscall and thunk paths are bypassed, even at PC zero.
- `get_state` and `set_state` include general registers, PC, SP, NZCV, vectors, FPCR, FPSR,
  TPIDR_EL0 and TPIDRRO_EL0. Restoring state clears the local exclusive reservation.
  `reset` clears registers and events while keeping guest mappings and translations.

The implementation is `Source/FrostCPU/FrostCPU.cpp` (the `ExecutionContext` implementation),
`FrostCapi.cpp` (C wrapper) and `FrostCrashReport.cpp`/`FrostFaultTrace.cpp` (small host stubs for
`CrashReport` and process profiling, plus per-thread fault tracing). `Source/FrostCPU/` is not compiled into Bifrost.

## Checking a change

With Capstone development headers and the x86 library installed, run
`make test-frost-effects` to build a separate `frost-run-effects` runner.
`make check` and Bifrost's `make verify` run it too, and skip it without Capstone.
It decodes the declared bodies during translation and rejects undeclared
GPR, XMM or flag writes, and reads of a cached vector register that the
declaration does not list. It rejects calls, returns and jumps except for
the two local jumps in unsigned 64-bit conversion, whose targets it checks.
It covers the declared SIMD bodies, CSET after flag
setup, BMI2 shifts, UBFM/SBFM, FCSEL, FP_MOVI, non-square-root scalar unary
operations, SCVTF/UCVTF and individual Q and lane transfers after their guards.
The CL fallback, allocator setup, guard decisions and recovery code stay
outside the check. Use fault tests and differential runs for memory
effects and guest behavior. Normal builds have no Capstone dependency.

FrostInst is the listing of the x86 code that FrostJIT makes. `make test-frostinst` (in `make check` and Bifrost's `make verify`) steps through about 300 common instructions and
short pieces of code, compares the x86 instructions that ran with [`frostinst.txt`](../Tests/Host/frostinst.txt), and names what got
longer or shorter. Each has the code of a new block (quick start, or Lean), of a hot one (Carry), and of a hot one as in an Android app:
with threads, tagged addresses and no checks before plain accesses. It also counts the instructions that read and write memory: what goes
beyond the ARM code's own loads and stores is mostly guest registers, flags and the pc. Of a loop it shows one pass. After a change that is meant to
alter it, run `make frostinst-update` and commit the listing with the change. It shows neither speed nor correctness, and leaves out
regions, C functions that the code calls and, except for its size, code that did not run. The answers are for a CPU with AVX2, FMA, BMI2, AES and SHA; without
them the check is skipped.

`make frostinst-show CODE='subs x0, x0, #1; b.ne .-4' GIVEN='x0 = 6' TIER=app` prints the same for any code and changes no file. Without `CODE` it reads
stdin, and without `TIER` it prints all three. x0 to x15 point at memory that holds zeros.

`make frostinst-race` times the loops that have a `race` line beside an older version, in turns on a quiet core, and prints the time next to the
instructions. The older version is the last commit if `Source/` has changes, else the one before the last change to it; `OLD=commit` picks another.
The first race builds it into the build folder. It names a difference only from 1% up and where the middle halves of the runs are apart. A loop of a few
instructions says little about a whole game.

Check the shared decoder and interpreter before changing native lowering. Use the typed IR
factories. What the interpreter steps is the translator's decision: the block splitter and the loop scans ask it
(`instr_will_call_interp`) and keep no list of their own.
For encoding changes, update the specs in [Tools/CodeGen](../Tools/CodeGen/), not the generated headers.

In this folder (the fixtures need an AArch64 musl cross compiler as `MUSL_CC`):

```sh
make frost-fixtures
make check
```

From a Bifrost checkout, which also runs the fixtures under `bifrost-emu` with `BIFROST_JIT_VERIFY`:

```sh
make setup-tests
make verify
bash Scripts/Testing/run_tests.sh --strict --filter 'jit|simd|fp'
bash Scripts/Testing/run_tests.sh --no-jit --strict --filter 'jit|simd|fp'
```

`BIFROST_IR_VALIDATE=1` checks each IR op against its row in `Ops.def` and its parameters. `BIFROST_JIT_VERIFY=1` compares eligible
single-threaded blocks against the interpreter on their first dispatch by default; it
disables some optimizations and stops replay when a second thread starts. Run threaded
and active-optimization fixtures normally, and confirm the changed path is hit. `BIFROST_JIT_STOP_STEPS=N` makes about one interpreter
step in N return without running its instruction, as a stop request does, so a block that leaves there with the wrong state shows. For
the core's own checks, see the [README](../README.md#build-and-test); for instruction comparisons, IR and x86 dumps
and timing controls, see Bifrost's `Docs/Development/TESTS.md` and `PROFILING.md`.
