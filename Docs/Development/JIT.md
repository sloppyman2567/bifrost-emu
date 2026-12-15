# JIT guide

How the JIT turns AArch64 code into x86_64 code, and what to do when you change it. Read this before working on the JIT, the decoder or the IR.

- [JIT history](../archive/JIT-history.md): why things are the way they are, with measurements and things that didn't work. Read the entry for what you're changing.
- [Source/FrostJIT/AGENTS.md](../../Source/FrostJIT/AGENTS.md): the rules that must not be broken, and the tests for them.
- [The old, long guide](../archive/JIT-guide-2.0.0-beta.3.md): notes on single instructions and old bugs.
- [Profiling](PROFILING.md), [speed](PERFORMANCE.md) and the [roadmap](../Project/roadmap.md).

## Overview

### Translation path

```text
AArch64 word
  → decode() / DecodedInst
  → translate_to_ir() / typed IR
  → optimize_ir() and validate_ir_block()
  → prepare_block_frame() / scratch space and vector caches
  → compile_ir_inst() / x86_64 code
  → publish and chain
```

| What | Where (in `Source/FrostJIT/` unless noted) |
|---|---|
| Decoder and interpreter, shared by both engines | `Source/Interpreter/` |
| IR operations, parameters, factories, validation | `IR/IR.hpp`, `Parameters.hpp`, `Factories.hpp`, `Passes/Validate.cpp` |
| Translating to IR and optimizing it | `IR/Translate/`, `IR/Passes/Optimize.cpp` |
| Building a block | `Compiler/BlockCompiler.cpp`, `BlockFrame.cpp`, `BlockAnalysis.cpp`, `SideExit.cpp`, `RegisterPassing.cpp` |
| Writing x86_64 code | `CodeGen/Integer/`, `CodeGen/FloatSIMD/`, `CodeGen/Native/`, `Backend/X86Emitter.cpp` |
| Register allocation | `RegisterAlloc/RegisterAllocator.cpp`; vectors in `CodeGen/FloatSIMD/VectorCache.cpp` |
| Carry's profile | `Carry/HotSide.cpp` |
| Running, publishing and invalidating code | `Runtime/Dispatch.cpp`, `CodeCache.cpp`, `Compilers.cpp`, `FaultHandler.cpp`, `Generations.cpp`, `Fork.cpp` |
| Disk cache | `Runtime/CacheRecording.cpp`, `PersistentCache.*` |

### Lean and Carry

- **Lean** compiles one block at a time, up to 32 instructions, or 64 for a loop body. The history calls it "Tier-1".
- **Carry** adds to Lean: blocks can go on past a forward branch, and registers are handed from one block to the next. It's on by default; `BIFROST_CARRY=0`
  turns it off. New code is translated the Lean way first, and a block gets Carry once it's hot (below).

The interpreter decides what's correct. It also runs any instruction the JIT can't.

### Single-threaded and multithreaded code

While the program has one thread, blocks are connected by patching jumps. When a second thread starts, that code is thrown away once. From then on,
published code never changes, and anything that has to change is kept in data the code reads.

### Host registers

RBX points to the CPU state, R10 to the start of guest memory, and RBP to the frame. R10 is loaded once when a chain of blocks is entered. Twelve registers can be
allocated: RAX, RCX, RDX, R8, R9, R11, R12 to R15, RSI and RDI. RSI and RDI are taken last. XMM3 to XMM15 hold guest vectors, and XMM0 to XMM2 are scratch.

## Adding or changing an instruction

1. Make `decode()` recognise it and read every field.
2. Get the interpreter right. An unsupported instruction has to raise an error, not do nothing.
3. Add the opcode to `IR.hpp`, its parameters to `Parameters.hpp`, its factory and reader to `Factories.hpp`, and its rules to `Validate.cpp`.
4. Translate it through the factory. Don't change `insts.back()` afterwards; forward skips use `set_skip_count()`.
5. Write the code generation in the matching `CodeGen/` directory. Watch for source and destination being the same register, zero-extension of W registers, the
   upper half of a vector when Q is 0, and CPUs without a feature.
6. Keep `BlockAnalysis.cpp` in step: it predicts which instructions fall back to the interpreter.
7. Think about chained blocks, loops and several threads. Add a small test and register it in `Scripts/Testing/run_tests.sh`.

`Tools/CodeGen/` generates the encoding tables. Change the spec, not the generated header. SIMD helpers come from `native_simd.txt` (`make nativegen`), and a
generated test compares every accepted encoding with QEMU's results.

## Guest state

**Vectors.** Each register in `CPU::v[32]` is 16 bytes and is moved in one piece. Don't load 16 bytes that were just written as two 8-byte halves: the CPU
can't forward that. A 64-bit vector result is zero-extended and stored as 16 bytes.

**Flags.** `CPU::nzcv_host` holds the flags the way `lahf; seto al` leaves them: N in bit 15, Z in bit 14, the inverted carry in bit 8 and V in bit 0. Loading them back
only changes RAX. Saving them for an operation that uses no fixed scratch preserves every mapped register. Flags stay in the host's own flags as long as nothing needs them elsewhere. A block may skip saving them only if the next block overwrites all four
before anything can fault, because a signal handler must see them. Inside a block, if the next `cmp`, `cmn` or `tst` comes before any other flag reader,
a fault exit can reconstruct the previous flags from the setter's inputs (`nzcv_lazy_`, `Flags.cpp`). The compiler
checks those inputs from the setter through the last possible fault, including writes before the first access. Test:
`jit_nzcv_fault`. In C++, use `nzcv()` and `set_nzcv()`.

The exit scan records only the prefix through that flag overwrite as a code dependency. A loop uses the same scan on its own words
and needs only the verdict. A pinned single-thread countdown can move an independent `subs xN, xN, #1` to the final `b.ne`.
The back edge uses host flags directly. A loop-header fault uses the incoming flags on the first trip and reconstructs the previous
subtraction's flags on later trips. Exits still publish all four flags. Recording and the shifted-address
proof apply the same rule: the entry snapshot uses a frame slot, not a guest address. Tests:
`jit_countdown` for both arithmetic paths and `test_jit_disk_cache.sh` for first and later load faults.

An immediate `ands` that writes a result can use one host AND for both the value and NZCV. If an
untagged scalar load already runs without a software check and feeds an adjacent `b.cond`, it can leave
the same flags in the host for that branch. NZCV is still saved before the load for the fault exit.
Tagged and software-checked loads keep their normal path. Test: `jit_nzcv_fault`.

A flags-only `cmn` with a foldable constant from 1 through `INT32_MAX` becomes an x86 compare
against its negative. This gives branches and selects the inverted carry they expect. Zero uses
addition because a compare with zero would give the wrong carry. Test: `jit_imm_flags_zext`.

**PC.** `cpu.pc` is right at the dispatcher, at exits and wherever C++ might read it. Inside chained code it's out of date. A block normally stores its own address
on entry if it calls C++. A fault exit supplies the exact instruction PC itself before calling its helper.

## Blocks

`translate_block` reads instructions until it reaches a branch, the size limit, the start of another block, or its limit of two calls or two interpreter fallbacks. A loop
that jumps back to its own start stays in one block, up to twice the size limit. That holds when another block already starts inside the loop too: a block
before the loop often runs into it and stops at the limit, and the loop is then translated through that start instead of being cut there.

Each compiler sets scratch stack offsets once. Virtual register 33 lives at RBP−8 when spilled, 34 at RBP−16, and
so on. Before the prologue, `prepare_block_frame` scans the final IR to size the frame and check whether to plan
a vector or scalar FP cache. Carry exits read spilled values at the same offsets.

### Exits and chaining

In tagged multithreaded code, a short scalar scan can keep multiple conditional returns to the same header in one region.
The scan stays on the same executable page and looks at most 12 instructions past the first backedge. A qualifying repeat keeps
pinned registers in the loop and checks the execution lease. Expiration still commits the guest registers and NZCV before
returning to the runtime; the final branch and deferred repeats also preserve flags. Other exits keep their existing paths.

Regression: `bash Scripts/Testing/test_jit_multi_latch.sh`.

- A direct exit is a slot. With one thread it's patched into a jump to the next block, past its prologue. With several threads it jumps through an `MtEdge`, which
  holds the target's address.
- After the last `cbz`, `cbnz`, `tbz` or `tbnz` tests a scratch value in RAX, the JIT can discard that value instead of
  writing a stack slot that neither successor reads. This needs the final use at the end of the block, with no
  self-loop, pins, register mirrors, Carry profile or side exits. Other RAX occupants still use normal writeback.
- Returns outside a proven call path and other indirect branches look up a table that each thread has (1,024 to 65,536 entries).
- Rarely used code, such as page checks and fault exits, exists once per JIT and is shared (`emit_cold_stubs`).
- System calls are run from C++ after leaving the block, so a thread that blocks in one isn't inside translated code. Graphics and audio calls stay inside.

### Loops

In a tagged-address multithreaded integer loop with no loop-carried flags or vector reconciliation, the branch can test for exit and fall through to the epoch poll. Where the body is close and the stop sentinel has already been checked on entry, an unchanged epoch can branch straight back with one short jump. Expiration still commits the iteration and returns to the dispatcher.

#### Loop pins

A loop keeps up to four guest registers in R12 to R15 for its whole run (`select_arch_pins`), and two more in RSI and RDI when it holds only
plain integer work and ordinary loads and stores, since a C call would lose those two.
Simple integer loops without memory stores or mid-block exits can keep up to three more values in R9, R11 and R8.
Those values must stay constant throughout the loop. `BIFROST_NO_EXTRA_PINS=1` keeps the limit at four. Instructions
read and write the registers there directly. `BIFROST_NO_PIN_INPLACE=1` turns the direct use off. Memory can be behind these registers, so every
exit and every fault writes them back. Tests: `jit_selfloop_pins`, `jit_pin_inplace`, `jit_extra_pins`.

A straight-line run of scalar loads and stores can also keep one repeatedly overwritten register in R12.
Each load replaces it only on success. A fault writes back the last completed value. This block does not
take a Carry register entry, which could need R12 for another input. Test: `jit_reg_pass`.

An address that scales a pinned register, such as `[x1, x2, lsl #3]`, names the pin as the `lea`'s index. The shift is fused into that
`lea` and no longer copies the register into a scratch one first.

#### Mid-block exits

A `cbz`, `cbnz`, `tbz`, `tbnz` or `b.cond` that leaves such a loop becomes an exit in the middle of the block (`SideExit.cpp`), a `b.cond` after an `fcmp` too. Its code is placed after the block and uses the
registers as they were at the branch. The exit writes pinned vectors back once, including loop-carried values, and clears dirty bits
only in its own snapshot. With one thread each exit has a stub entry in `blocks_`; with several it's one more edge. These blocks aren't checked by differential
replay and aren't stored in the disk cache. Test: `jit_side_exit`.

### Carry formation

With Carry, any forward conditional branch can become a mid-block exit, up to six in a block, except a `b.cond` right after an `fcmp` outside a loop
(its exit costs more than the edge it saves there). The block continues with the instruction after the branch.
Backward conditional branches still end it. It's off while the disk cache is recording. For an Android app it's "JIT Carry" on the settings page.

A promoted Carry block can fold a short `tbz` or `tbnz` diamond when both arms just copy a full vector into the same
destination and jump to the same next instruction. If the three vector registers are distinct, the JIT can broadcast
the tested bit as a mask and select between the two sources. Both arms and the join must fit on the same page as
the test. All five source words stay in the invalidation range; either arm can still be entered separately.
Test: `jit_mt_publication`.

A Carry block also goes on through an unconditional `b`, so a shared ending like `str x3, [x5]; ret` runs in the block instead of one
of its own. Every block that jumps there translates its own copy, so it only does this when the code there is short and straight: the
path must end (a return, call, indirect branch or backward branch) within 16 instructions, fit in the block and hold no forward
conditional branch. A copied branch would share its follow choice with the blocks that already have it, though it's reached another
way there. It doesn't follow a jump to its own start, into code it already holds, to a loop head, onto a path that branches back to its
start (that would make a loop, and short loops lose more at their entry than they save), or to a native libc routine. `-v` prints how
many it followed. Test: `jit_carry_follow` (`jump` modes).

### Lean first, Carry when hot

With Carry on, a fresh translation starts as Lean. [Disk hits](#persistent-translation-cache) have a separate threshold. If Carry would translate it differently, it counts its entries, and after 2,048
(`BIFROST_CARRY_AFTER`; 0 gives every block Carry at once) it leaves for the dispatcher before it runs. `carry_promote` marks it hot and throws it away,
and the next translation uses Carry. That translation goes on through code that has a block of its own by now, as a first translation would; stopping
there made the blocks short and lost most of Carry's gain. When it picks its register entry, predecessors that are still Lean don't count; they adapt to
the entry once they get Carry themselves. Existing conditional self-loops do not count, and neither do recording or verification. Tests: the last run of
`jit_carry_follow` and of `jit_reg_pass`.

A promoted path can span 64 guest instructions when Carry can form side exits. The first translation still uses
the Lean limit. Dense IR, calls and the six profiled exits can end the path earlier. `BIFROST_JIT_BLOCK_LIMIT`
sets the same instruction limit for both translations. The loop probe keeps its separate limit of twice the Lean limit.

### Carry loops with an unconditional back edge

A loop can check for an exit partway through a scan and finish with an unconditional `b` to its own start.
It used to take a chain slot on every repeat, even when all the instructions were already in one block.
A frequent **entry** alone is a poor signal: a lookup that almost always succeeds on its first probe
pays the cost of loading pins but rarely gets to reuse them.

After normal Lean-to-Carry promotion, a multithreaded block can use Carry's 1,024-pass profile to count
exits instead of choosing a branch to flip. At least four passes in five must repeat. The budget trips
before the last entry runs, so a sample of 1,023 completed passes permits at most 204 exits.
The next translation rechecks the actual IR: up to 64 contiguous guest instructions, one to six conditional
exits outside the loop, an integer register read before its first write, and only supported scalar operations.
Calls and vector work stay out. The counters guide selection; correctness does not depend on their accuracy.

On a repeat, the body keeps its pins and checks the execution lease. The entry checks the callback stop
address. Side exits, faults and expired leases commit the state at their own exit points. The allocator
favors inputs used across iterations and values live through a high multiply: `mul` can overwrite RAX
and RDX without spilling an operand held in a pin.

This is automatic with default Carry settings. `BIFROST_CARRY_AFTER=0` skips the promotion step,
so it does not run this probe. Disabling Carry, hot-side profiling (`BIFROST_NO_CARRY_FOLLOW=1`),
chaining, self-loops, pins or side exits also disables the optimization. Block statistics (including
`-v`) and differential replay do not exercise this path. Run `bash Scripts/Testing/test_jit_hot_region.sh`
for the threaded exit and invalidation checks.

The decision and pinned code live only in memory. Recording and shifted proof compiles cannot select
the region. Neither the disk record layout nor the chaining ABI changes; the existing cache fingerprint
already includes the JIT image's build ID or a hash of the image when the ID is absent.

In an isolated replay of the 14-instruction Melon Sandbox IL2CPP probe loop at RVA `0x4750000`,
median paired thread CPU time changed by **+0.44%, +0.66%, −9.98%, −18.97%** at 40%, 70%, 85% and
95% synthetic table occupancy respectively (16 alternating pairs per case versus the pre-change build,
QEMU-checked results). These are lookup costs, not game frame times. The lighter two cases kept the
ordinary path after profiling. Profiling adds a translation even on rejection. Across 24 paired runs,
median total translation CPU time for this header went from 27.1 to 40.4 µs at 40% occupancy and from
27.6 to 43.0 µs at 85% occupancy.

### Direct calls and returns

With chain-skip on, a promoted Carry path can follow one direct `BL`. It writes the return address to X30
and keeps translating at the callee. When it reaches `RET X30`, it can continue in the caller if every
instruction on the path is known to preserve X30. The proof uses the actual IR before optimization.
A write to X30, an unknown operation or a different return register leaves the return indirect.
The callee and the resumed caller are separate code ranges for invalidation.

Both followed edges check the host callback stop address. A return also checks for a waiting native
caller. Either stop commits the guest state and leaves without chaining. The normal path keeps the same
JIT frame and can reuse values across both edges. Indirect calls still end the block under chain-skip.
`BIFROST_NO_BL_CALL=1` disables direct call following. The `-v` counts are translations, including
retranslations. Tests: `jit_mt_publication`, `jit_reg_pass`, `jit_call_helpers` and `test_long_call_loop`.

### Following the hot side of an exit

A block like that counts how often each exit is taken. After 1,024 runs, `carry_trip` picks the first exit that's taken more than half the time and throws the block away, and the new
translation follows that side instead. A block that loops to itself counts each trip around the loop as a run too, because its back edge skips the
entry. Following a branch can close a loop like that, and the loop's own exit would otherwise look like the hot side. The choice is kept per branch
and shared by every block that has the branch, so a trip sets it to what that block measured rather than switching it back and forth. A branch is
flipped at most twice and a block is redone at most three times. Test: `jit_carry_follow`.

### Register passing

When a block ends, some guest registers are still in host registers. The exit records which ones (its layout, up to seven). If the next block needs exactly those, it's entered past
its loads. If some are missing, a small stub loads them first. A block that reads a register first takes the host register most of the blocks that jump to it leave it in,
so fewer of those edges need the stub. A block translated after such a successor knows its entry, so the exit to it first moves the registers it
holds elsewhere and loads the few it lacks, and the edge takes the register entry too. Memory agrees with the layout at every chain slot.
Loops don't get a register entry. A short scalar Carry loop in MT that is already hot can pass copies on a normal side exit: it writes the
branch's guest state once, then offers the registers that survived the exit to that successor. It never adds a load to reconcile that edge.
Faults and returns to the dispatcher still see complete guest state. `BIFROST_JIT_VERIFY`, recording and indirect exits do not use register
passing. `BIFROST_NO_REG_PASS=1` turns it off. Tests: `jit_reg_pass` and `test_jit_hot_region.sh`.

Inside a Carry path with side exits, a later write can replace a general-purpose register before anything reads
it back. The earlier value stays in its temporary through the last branch or access that can observe it.
A taken exit or a fault writes that value back from the captured host register or spill slot. The continuing
path avoids the write. Calls and instructions the scan doesn't understand end the search. Test: `jit_reg_pass`.

### Register allocation and peepholes

The IR optimizer tracks which virtual registers supply copies and cached guest register loads. When an instruction
writes a virtual register above the highest source seen since a table was cleared, that table needs no scan.
Constants, live registers and pending stores are looked up by key alone.
The initial atomic check also notes repeated store destinations and zero extensions. Neither forwarding nor folding adds
register stores, so a block with no repeated destination skips both dead-store scans. A destination-mask collision only
runs the full checks, including register bank and memory barriers. A block without ZEXT skips width analysis.

A value's register is free after its last use. Without register mirrors, the compiler checks the original operands against
the last-use table instead of building release lists. With mirrors, a side exit can extend a value to an implicit reader,
and release can rebind a host register, so these blocks keep ordered lists. An in-place destination is never released as a
source. When registers run out, the value needed furthest in the future is evicted. The compiler builds ordered read
lists on the first eviction query, once per block, using the original IR. Pin and register-mirror planning need them
earlier and keep the eager scan. A temporary pin during code generation does not suppress a deferred scan.

`BlockCompiler.cpp` decides in advance which
instructions to fold together, and the code generator checks the same conditions again. If the two disagree, a value can end up nowhere.

High-half multiply keeps one operand in its allocated register. Only RAX and RDX need evacuation.
On BMI2 hosts, variable left, right and arithmetic right shifts take the count from its current register.
A W-form shift using BMI2 or a W-form NOT can supply its own zero extension when that
extension is the only reader. If a shift folds to a count of zero, an explicit 32-bit move
still clears the upper half.
Variable rotates, older hosts and `BIFROST_NO_BMI2_SHIFT=1` use CL for variable counts.
Same-source `EXTR` with a nonzero immediate uses the existing rotate operation;
distinct inputs still use shifts and OR, and a zero count reads the low input directly.
W-form results still zero-extend. See `jit_bfext`.
Immediate shifts keep allocated GPRs in place when saving flags because they don't need CL.
A 64-bit left shift by 4–63 can also use SHLX to preserve live host flags when its input is a
consumed temporary and a register is free for the count. Otherwise it keeps the immediate shift.
Tests: `jit_mulh_shift`, `jit_nzcv_fault`.

## Guest memory

### Guards

A normal load or store, a single Q register or a single element of a vector (`ld1 {v0.s}[1]`) included, checks the address against the end of guest memory and then accesses it directly. Guest page protection is the host's own, so a forbidden access faults and is
handled. Pointer tags (Android, or a Linux program that turned tagged addresses on) are removed from a copy of the address. A second access to an address that was just checked skips the check (`scan_covered_guards`).
On BMI2 hosts, guarded scalar accesses can keep the low 56 bits with `bzhi` instead of loading a mask. With no offset the destination supplies the count. For a displaced stack access that needs a gate check, the gate scratch supplies it after the address addition. `BIFROST_NO_BZHI=1` forces the old header mask. Nonzero offsets still add before masking. The original tagged pointer, page checks and fault recovery are unchanged.
When recording code for disk or otherwise using the header mask, a scalar load can remove the tag
from its own last-use address temporary. The emitter drops the temporary's register mapping but keeps
the register reserved for the checks and load. This requires zero remaining displacement, deferred
guards and no existing pin, register-passing mirror or pending Carry write. It never consumes a guest
register. Stores, pairs, vector and acquire loads keep their old paths. See the
[Android table lookup measurements](../archive/perf/tagged-scalar-addresses-2026-12-14.md).
Tagged integer pairs can share one bounds and page check for their full 8- or 16-byte span. The same applies to
adjacent Q transfers from one tagged LDP/STP: the first checks all 32 bytes after adding its displacement and
removing the tag. The second can reuse that address at +16 only if no code intervenes and its scratch register is
still free. Both accesses keep separate native fault sites. A closed gate checks the full bound and the first and last
pages inline for Q pairs, never through the 16-byte integer stub. Recording keeps separate checks.

On the Ryzen 7 5800X3D, 10 matched pairs with compiler-generated NDK r30 workloads cut median paired time
by 4.4% for the Android mixed loop and 6.0% for the 64×64 matrix. The 128×128 matrix loop had no eligible
Q pairs and was unchanged in disassembly. These are kernel timings on the then-current local build, not game FPS.

Consecutive Q loads or consecutive Q stores at increasing offsets from the same temporary can also reuse the
normalized address. The first address is already inside the guest window (at most 2^46 bytes), so adding a
nonnegative signed 32-bit difference cannot carry into bit 56. Each separate instruction keeps its own
bounds gate, page checks and fault recovery. Changing direction or base, or emitting intervening code, ends reuse.
In six held-out Android pairs against the pair-only build, this cut 128×128 matrix time by 5.82%
and 64×64 time by 1.12%; the mixed loop was flat. The 128×128 loop went from nine masks to four
and kept all nine gates. Tag-off hot code was byte-identical in both checked loops.

A Linux program skips the check altogether until it turns tagged addresses on or opens a userfaultfd (`access_unguarded`): a wild pointer past guest memory then
reaches whatever the host has mapped there, and faults only if nothing is. An address up to 1 GiB below zero (a small negative offset from a null pointer)
wraps to just below guest memory, where a 1 GiB empty gap makes it fault; the JIT's own header page sits below that gap. Opening a userfaultfd replaces the
JIT with one that checks again, because a page registered as missing can read zero on the host. Android always checks. Tests: `jit_wild_pointer`,
`jit_window_bounds`, `test_userfaultfd`.

When an access needs neither a check nor tag removal, the scalar and single-Q emitters put the constant offset
directly in the x86 memory operand. The fault site still points at the load or store. A checked access forms the
full address first, as does a tagged access before it clears the top byte. A scalar store or a load into a pin or
XMM only reserves a page-check register when it can reach the page checks.

### Registered native memory faults

The signal handler only accepts a fault from a known instruction, inside a `FaultScope`, with the right memory base and an address in guest memory; a SIGSEGV
from such an instruction is taken even outside guest memory, since an unchecked access can fault there. It then jumps to that
instruction's recovery code, which puts the guest state back and runs the instruction in the interpreter. Each 256 KiB chunk of code has its own sorted list of
these instructions. The lists are a sparse reservation and opt out of transparent huge pages (`HostPagePolicy.hpp`), so one fault site does not commit 2 MiB.
For tagged addresses, a self-loop keeps its ordinary exits together. The compiler places eligible fault handlers and shared page-check calls at the far end of the same chunk. The loop and its handlers retire together. The usual multithreaded entry jumps straight to the aligned loop body.
An in-place `adds` or `subs` by a positive constant can restore its input from the result on a fault. It then repeats the flag calculation at the original width. A later write to the input prevents that shortcut.
Tests: `jit_host_fault`, `jit_nzcv_fault`.

### Software page checks

One byte in front of guest memory switches all accesses to a slower check. It's only set while a page is registered with userfaultfd and missing, because the host's protection can't
show that. A thread can pass the check just before another thread empties the page, so a registered range that Bifrost empties is also registered with the host kernel
(`HostUserfault.cpp`): the late access faults and becomes the guest's SIGBUS. Tests: `memory_dontunmap`, `test_userfaultfd`, `test_mem_guard`, `jit_guard_stubs`.

### Atomics and exclusives

LSE atomics are native. For `CAS`, the expected value comes from the current mapping of Rs. In a self-loop
the pin can be newer than the saved register. Rs = 31 means zero, not the stack pointer. Test: `test_lse_inline`.

On success, a fault-recoverable `LDADD` keeps the old value from `lock xadd` in RCX for the next guest register
write. An inline interpreter fallback still uses a spill slot so both paths agree. Test: `jit_lse_widths`.

`LDXR` and `STXR` follow one protocol everywhere (`ExclusiveMonitor.hpp`), and the pair versions run in the interpreter. A store must reach memory
exactly once. A store whose reservation is already stale fails before it takes the bucket. The translated store takes the bucket with one compare-exchange
that needs it unlocked and still at the reservation's version, so a bucket another thread holds fails the store at once instead of making it wait (the
architecture allows a store-exclusive to fail, and guest loops retry). A store-release can't fail and waits for the bucket.

A straight-line 32-bit load-exclusive, add-immediate, store-exclusive and status-branch retry can reuse the bucket address
when both accesses name the same temporary. The temporary host spill is local to that block and attempt; both memory guards,
the tag and version checks, and both compare-exchanges remain. `jit_llsc_native` covers restart at either fault.

### Guest memory barriers

`DMB LD` and `DMB ST` need no instruction on x86. A full `DMB` and any `DSB` is one `lock not`. The barrier stays in the IR either way, so nothing is moved across it.
Test: `test_atomic_stress`.

### Host-native memcpy, memmove and memset

The loader finds the guest's own routines by name. A call for 1 KiB or more runs the host's version, if all the memory is accessible. Otherwise the guest's routine runs, so faults happen
where they always did. Stripped libraries have no names, so it doesn't work for those. `BIFROST_NO_NATIVE_LIBC=1` turns it off. Tests: `jit_native_libc`, `test_native_libc_mt`.

## Floating point and SIMD

- NaNs follow Arm's rules. When a result is NaN, the instruction runs again in the interpreter, in code placed after the block. FPCR.DN works; FZ, rounding modes,
  FPSR flags and floating-point traps don't apply to native arithmetic.
- Fused operations use one FMA3 instruction. For adjacent full-width NEON FMLA/FMLS with resident operands, FrostJIT can
  keep two to four updates to one accumulator in XMM0 and check the final result once. A NaN cannot disappear through
  another fused update to the same lane. Two independent results can instead share one unordered compare of XMM0
  and XMM2. For an indexed input in such a pair, FMA213 writes over the temporary broadcast rather than
  copying the old destination. No architectural result is written before the check. A NaN takes the original
  sequence with per-instruction checks and commits, so replay still applies Arm's NaN priority in order. Half-width, dependent
  multiplicands, missing pins, disk recording and verification use the individual guards. Carry can group instructions
  with register passing when no temporary is released and no delayed guest write crosses the group. That keeps the
  captured register layout valid for every instruction on replay. Test: `jit_simd_fp_nan`.
- Two adjacent full-width NEON FMULs of the same element width can also share a NaN check.
  The second must not use the first result. The vector allocator protects both operations' sources
  and old destinations, with at most one reload before the check. The unordered check covers both
  results, and if needed the cold code replays the original multiplications in guest order. Register
  mirrors, narrower or indexed products, disk recording and verification keep the individual paths.
  Test: `jit_simd_fp_indexed` (ordinary run).
- A register-only `SUBS Xn, Xn, #1; B.NE` countdown loop with 4–16 full-width FP32 FMLA/FMLS operations can update its accumulator pins directly.
  Each entry runs the first trip with ordinary NaN guards. If any guard replays, all remaining trips stay guarded.
  Otherwise each accumulator lane either adds only exact finite products or has already settled at an infinity of fixed
  sign. Opposite infinities, invalid products and input NaNs would have triggered replay. This requires invariant
  multiplicands, no memory or side exits, and the same pins throughout. Register passing, disk recording and verification
  exclude the path. Test: `jit_simd_fp_nan`. See [the measurements](../archive/JIT-history.md#use-one-guarded-trip-for-fma-countdowns-2026-12-14).
- `fcmp` followed by `b.cond` is one compare and one or two jumps.
- The stack-slot scan also checks whether a block might use a vector or scalar FP register. Integer-only blocks skip both
  register-cache planners after the usual reset. Register loads and stores check the bank; unfamiliar operations keep both
  planning paths available.
- Vectors stay in XMM registers within a block when every operation allows it. Blocks with only scalar float code use the same cache: a
  result zeroes the rest of its register in the XMM, and each changed register is written back once, 16 bytes, when the block leaves. A smaller
  cache that holds only the low half is kept for blocks the main one turns down.
- A scalar operation reads its cached operands where they are, with a three-operand AVX instruction, and builds the result in a
  scratch register. Where one is still copied there (the sum a fused multiply-add adds to, `fmov`), it's a full `movaps`: a `movss`
  copy would wait for the previous operation's result and turn the whole block into one chain.
- In blocks with packed FP arithmetic or fused multiply-add, a pinned scalar FP32 result uses `vinsertps` to copy the low
  lane and clear the other three. Both inputs are the scratch register, so the old destination cannot stall the write.
  Scalar-only blocks keep `xorps; movss`. `jit_fp_ldst_cache` checks the upper lanes and signed zero.
- Vector shifts by a constant work on the whole register with 128-bit instructions.
- With both vectors cached, `DUP` broadcasts a 32- or 64-bit lane directly into the destination XMM, even if it
  also holds the source. The `.2s` form then clears the upper half. Test: `jit_native_simd_alias`.
- Cached 128-bit byte and halfword `UZP1`/`UZP2` use shifts and a pack instead of building shuffle masks. The selected lanes
  already fit in the packed width, so none saturate. Narrow and uncached forms keep their old paths.
- With cached registers, `EXT`, the bit selects (`BSL`, `BIT`, `BIF`), widening shifts, widening add, subtract and multiply, and 16-
  and 32-bit `MLA`, `MLS` and `MUL` work straight on them with three-operand AVX instructions.
  The halfword indexed widening multiply and accumulate/subtract forms also stay in the full-vector cache;
  the existing SSE arithmetic uses reserved scratch registers, including when the destination aliases a source.
  Low-half unsigned byte-to-halfword `UABDL` can remain cached, using byte max/min and subtraction before widening.
  The high-half, signed and accumulating forms are unchanged.
- `LD1` to `LD4` and `ST1` to `ST4` are native, the single-lane forms included, and so is `LD1R`. If one faults, no register has changed.
  Full-width byte `ST3` shares a shuffle mask across the three channels of each 16-byte output chunk.
  Byte shifts align the channels; the guard and the three stores are unchanged.
- `Tools/CodeGen/native_simd.txt` lists a further set of encodings by kind, among them the saturating and rounding integer
  forms, scalar pairwise and FP across-lanes reductions and the vector conversions with fraction bits. Their common
  arrangements are inline SSE or AVX2; the rest call a C++ helper per kind in `CodeGen/Native/`, which must preserve R10. A
  helper call is a boundary for the vector cache: every cached vector is written back before it and reloaded when next read.
  Saturation sets FPSR.QC. `jit_native_simd_gen` runs every listed encoding and compares its result and QC with QEMU.
- The register shifts `SQSHL`, `SRSHL` and `SQRSHL` (and `UQSHL`, `URSHL`, `UQRSHL`) on bytes and halfwords are inline too. x86 has no
  variable shift below AVX-512BW, so eight lanes at a time widen to dwords in YMM0-2, shift with `vpsllvd`/`vpsravd`, clamp for the
  saturating forms, narrow and run `vzeroupper`. Saturating word forms, 64-bit lanes and the scalar forms still call the helper.

## Multithreaded code

### Publication

Other threads may be running a block while it's replaced, so only data changes, never code. Removing a block clears the addresses that lead to it. Its code stays until its chunk is recycled
or the whole cache is released ([A full cache](#a-full-cache)).

Each target lists the edges that jump to it. On publication, an edge reuses the space for its target pointer to hold the next edge.
It also remembers which pointer leads to it, so retiring a source can unlink each edge in constant time. Replacing a target still visits all its callers.

When the JIT retires a block, it puts the block's address in a ring. Each thread reads the ring before it looks up code and
removes those addresses from its own caches. A busy writer can wrap around and overwrite an address while another thread
is reading. The reader checks again after it finishes. If it fell a full ring behind, it clears its local caches.

With a code cache budget of at least 128 MiB, the shared JIT keeps the last 16,384 retirements instead of 4,096.
That costs another 128 KiB per shared JIT, not per compiler or thread. A thread that returns during a large cleanup
can keep unrelated entries instead of looking them all up again. With few entries, scanning the extra addresses
can cost more than the lookups. Set `BIFROST_JIT_LARGE_RETIRE_RING=0` to use 4,096 slots, or `=1` to try 16,384
with a smaller budget. Other values use the budget rule. Per-thread JITs and allocation failures keep 4,096 slots.
Check `retire_slots` on the `-v` recycling line for the active size.

Tests: `jit_mt_loops`, `jit_mt_publication`.

### Preemption

`g_jit_preempt_epoch` changes every millisecond, and whenever code is invalidated. Backward jumps and indirect branches compare it and return to the dispatcher if it changed.
Single-threaded code counts 256 jumps instead. `cpu.jit_stop_pc` is checked once when a loop is entered.

### Several compilers at once

Several threads can translate at the same time (`Runtime/Compilers.cpp`). The **core** is the main `FrostJIT` object, which owns the code buffer and tables. A **compiler** is another
`FrostJIT` object that uses them. A thread takes a compiler, translates without a lock, and publishes the result under the table lock (`adopt_staged`). There's one
compiler per CPU, at most 16, and a thread gets the one it had last if it's free.

- Everything a compile creates stays in its compiler until it's published. Generated code never refers to a compiler, only to the core.
- Use `with_table` to read the core's tables. Three filters (`block_starts_`, `carry_tripped_` and `carry_hot_starts_`, all `PcFilter`) say without a lock that an address isn't in a table, which is the usual answer.
- `mt_targets_` has one record per jump target, with its own small locks. A compile finds its records before it takes the table lock.
- Publishing is the only part that can't overlap, so as much as possible is prepared before it.
- The tables grow in pieces (`GrowingTables.hpp`, `CodeIndex.hpp`), because growing one big table used to stop every thread for 26 ms.
- Each compiler writes into its own 256 KiB chunk of the code buffer.
- If code is invalidated while it's being translated, it's translated again under the table lock.
- If two threads need the same block, the second one waits.
- There's only one compiler with `BIFROST_JIT_COMPILERS=1`, per-thread JITs, `BIFROST_JIT_VERIFY`, the disk cache, or a small code cache.

Test: `jit_mt_compile` ([numbers](../archive/JIT-history.md#several-threads-translate-at-once-2026-11-25)).

## The code cache

### Invalidation

Whoever invalidates code gives a reason. Cache maintenance covers exact 64-byte lines, and mapping changes cover pages. After cache maintenance or `mprotect`, a block is kept if its
instructions are the same and still executable. `CodeIndex` finds the affected blocks, so changes to plain data don't stop other threads. Test: `jit_cache_invalidation`.

### A full cache

The cache uses 512 MiB by default (`BIFROST_JIT_CACHE_MB`), split into 256 KiB chunks. Every compiler, the core included, writes into a chunk of its own,
so a block never spans two. When only a sixteenth of the cache is left, the oldest eighth of the full chunks is recycled (`Runtime/CodeRecycling.cpp`):

- Their blocks are retired the way changed code is: chain slots, edges, direct calls and dispatch caches stop pointing at them. A hot block among them
  is translated again on its next run, as Carry straight away if it had been promoted.
- In multithreaded mode the first request starts one worker. It retires blocks and rebuilds the tables in short slices, letting compilers and
  readers through between them. It sleeps between requests. It inherits a mask that keeps guest-directed signals off the worker
  so they can interrupt a blocked guest syscall. Single-threaded mode and a failed worker start keep the work on the caller.
- The bytes are reused once every thread has passed a dispatch boundary since then, or is parked in a syscall (`jit_generations::fence` and `passed`,
  `Runtime/Generations.hpp`). The requesting thread must cross that boundary too. Each new lease resets just its chunk, including fault sites,
  Carry profiles, Lean budgets and edge ownership.
- A compile that finds no free chunk meanwhile interprets and tries again next time. If the fence is still blocked after 100 ms, or with nothing left
  to recycle, the old path takes over: a new cache replaces the full one, the old one is released when no thread can still be using it, and only one old
  cache can wait for that. Until then, a full new one falls back to the interpreter.
- When the tables beside the code have doubled, new translations start using fresh tables. Each older block keeps a bit saying
  which tables hold its instruction words, flag dependencies and register layouts. The JIT copies them a few buckets at a time,
  so other threads can look up, replace or invalidate blocks between slices. Only drained chunks' edge cells can be freed.
  The compiler selects the fresh tables before it records which registers each jump passes to the next block.
  The JIT forgets retired addresses, sweeps unused jump targets and prunes the code index in batches.

Only the emulator's shared JIT recycles; per-thread JITs keep the old path. `[JIT] recycling:` in the `-v` stats counts rounds, retired blocks, reused
chunks, waits, rebuilds and forgotten jump-target records. Tests: `jit_cache`, `jit_generations`, `jit_mt_publication`.

### Persistent translation cache

Experimental and off by default (`--jit-disk-cache`). It saves Lean translations of code that comes from files. For a restricted set of
straight-line integer and memory operations ending in a branch, the recorder can identify all address fields from one
emission. Otherwise it compiles again at a shifted guest address and accepts only explained differences.
Blocks with mid-block exits aren't saved. Recording costs extra time on the first run. A hit still
checks the guest instructions and dependencies before installing the translation. The cache is private to your user: a CRC32C
detects damaged records, not malicious changes. Older formats are ignored.

Recording and the shifted check use the same within-block flag liveness scan.
This scan skips a save only if a full NZCV setter comes before any reader,
memory access or exit. Neither path uses fault-time flag recomputation.

After consecutive requests for adjacent records, the reader fetches up to 8 KiB at a time into a thread-local buffer.
It still validates each hit separately. A merge keeps records of the same age in input order and sorts the lookup index by key.

An eligible Lean block reused from disk becomes Carry **in memory** on its 5,120th entry by default. It takes more reuse than a fresh
translation to justify recompiling an inexpensive hit during startup. A positive `BIFROST_CARRY_AFTER` overrides both
thresholds. The installer counts entries to
forward conditional blocks with a fall-through slot and a shared entry just after the cold setup. This requires Carry,
chaining, chain-skip and side exits. Calls, services and self-loops are excluded.
A recoverable memory guard writes the exact instruction PC before calling
its fault helper. When recording a block with no inline entry PC store, that helper alone needs no extra
entry stub, so a replay can count the common entry. Other helpers keep their normal PC entry.
Both direct edges and dispatcher entries
spend the same budget. At the threshold the ordinary Carry path retires the entry and retranslates it from guest memory.
The promoted code is never saved. A later process starts again with Lean. If a cached block previously earned Carry at
the default threshold, up to 128 such hits per launch can instead promote on entry 256. History is a hint, not code: the
Lean record still has to pass validation, and recompilation uses the current guest code. Explicit thresholds bypass history.
Recording and verification do not count;
`BIFROST_CARRY=0` and the immediate compiler setting (`BIFROST_CARRY_AFTER=0`) leave cache hits as Lean without a budget.
Test: `jit_carry_follow`.

Recording finishes before publication and copies only the fault entries added by this block. Eligible blocks with ADR/ADRP
or a terminal BL/BLR can use one emission. Their address or return address stays separate from ordinary constants and
is relocated when the block is loaded. Literal loads, native in-block calls, self-loop slots and unclassified immediates
still need the second compile. The comparison checks even the bytes between relocations. `BIFROST_JIT_DISK_CACHE=verify` runs that independent compile on single-emission candidates too, compares the
complete canonical records and uses only the checked result. In verbose stats, `typed` counts those candidates (not disk
hits) and `typed_mismatches` counts disagreements with the independent compile. Expect zero disagreements.

[Compare cold and warm runs](PROFILING.md#compare-cold-and-warm-jit-runs) with a separate cache directory.

Set `BIFROST_JIT_DISK_CACHE_MB=256` to budget 256 MiB per app (default 512). A merge reserves a sixteenth of the budget for new
records, increasing to a quarter as the set grows over budget. This isn't a hard limit across concurrent writers or
temporary merge files. Test: `jit_disk_cache`.

### Fork children keep the JIT

A forked child keeps its parent's translations. `fork_guest` takes all the JIT's locks or none, and no compiler may be busy. If it can't get them in 3 seconds, the child runs in the
interpreter until it calls `execve`. Test: `test_fork_jit`.

## Planned codegen: retaining guest state across regions

Carry already follows direct branches and one direct call with a proven return. Recording longer paths through nested calls and indirect branches is still planned. A region here is one hot
path through several blocks, translated as one, so guest registers can stay in host registers along it with no entry or exit work between the blocks.

Paths come before loops because games spread their time over many blocks, loops of several blocks are a small part of it, and many blocks end in a
return or another indirect branch ([numbers](../archive/JIT-history.md#region-planning-what-solar-smashs-block-edges-cost-2026-12-08)).

- **Start:** a block that gets hot, using the count it already has, and that isn't inside a region. No new counters.
- **Record:** the interpreter runs on from there once and notes the path: which way each branch went and where calls and indirect branches went.
- **Translate:** a branch becomes a side exit. A call goes on into the function it calls, and the return is checked against the recorded address. An
  indirect branch is checked against where it went. The register allocator stays as it is.
- **Repair:** a check that fails too often gets the region rebuilt, a limited number of times.
- **Stop:** at a system call, back at its own start (a loop), at another region's start, at a length limit, and before it touches far more guest
  registers than the host can hold at once. A longer path isn't better if it only spills.

Steps, each one measured in a game before the next:

1. Measure longer hot blocks and deferred register writes in a game.
2. Record nested calls and guard returns whose target can change.
3. Follow the usual target of an indirect branch.
4. Later: loops of several blocks, which need registers agreed where paths meet.

Rules for all of them:

- Registers, flags and vectors are exact at every fault and exit.
- With several threads, switch to a region by changing one address. Regions aren't saved to disk at first.
- Tests force a region to be built, compare with the interpreter and never depend on timing. `BIFROST_JIT_VERIFY` turns side exits off, so it can't check them.

[What carrying registers could gain at most](../archive/JIT-history.md#carry-ceiling-guest-register-moves-in-coremark-2026-11-24), and the [roadmap](../Project/roadmap.md).

## Checking a change

```bash
make verify                                                       # compares with the interpreter, and runs the threaded tests
bash Scripts/Testing/run_tests.sh --strict --filter 'jit|simd|fp'    # a part of the tests
BIFROST_IR_VALIDATE=1 ./bifrost-emu program                       # checks the IR
BIFROST_JIT_VERIFY=1 ./bifrost-emu program                        # compares every block with the interpreter (one thread)
./bifrost-emu --no-jit program                                    # interpreter only
```

The comparison with the interpreter stops when a second thread starts, and says so. Threaded code is checked against known results instead.

### Measuring

- Count instructions first (`perf stat -e instructions:u`), because that number is stable. Cycles can change by 15% just from where the code lands, so try several placements.
- To see which instructions cost time, use `perf record -e ibs_op/cnt_ctl=1,swfilt=1/u` with `BIFROST_JIT_DUMP=1`.
- For translation time, look at the `[JIT] compile:` line of `-v`. `Scripts/Android/test_android_jni.py` is a good test that opens no window.
- For CoreMark, set the CPU governor to `performance`, run for at least ten seconds and check the CRC.
