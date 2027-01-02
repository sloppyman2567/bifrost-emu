# JIT history

Dated optimization checkpoints, measurements and fixes moved out of [the JIT guide](../JIT.md) unchanged; the sections moved most recently come first. Their measurements describe the revisions they were recorded on, not the current executable. The guide and `Source/FrostJIT/AGENTS.md` hold the current contracts.

## A short entry count for Lean blocks and blocks from the disk cache (2027-01-01)

A block loaded from the disk cache took twice the memory of a new one: 227 bytes against 125 in a program with 40,000 functions. Of these, 92 were the count of its entries
and the exit for when it runs out: the addresses of the JIT, the count, the block and the function, each loaded whole. They now work as in quick start's blocks: the count is
a word beside the code buffer, one instruction of 7 bytes, and the exit is a call of a shared stub with the block's pc behind it, 16 bytes. New Lean blocks have it too: of the
309 entries in the FrostInst listing 103 got shorter and none longer.

That program, loaded from the cache with 8 threads on a Ryzen 7 5800X3D: 59 MB of code instead of 80. Blocks that Firefox and Umamusume had saved take about 170 bytes
without the count, so the same share is to be expected there; neither was run.

The cache itself no longer saves time where quick start covers the code. Android 15's `dex2oat64` compiling okhttp.jar, one core, medians of 12 in turns: 281 ms of CPU time
without the cache and 284 with a full one, at most 209 and 231 MB resident. The program with 40,000 functions takes 341 ms new and 558 loaded. Loading still makes better
code than quick start, and code that quick start leaves to Lean, such as vectors, costs more to make; no game was measured.

## Smaller records for each block, side by side (2027-01-01)

Firefox used 6.3 GB in ten processes a minute after its start: 2.3 GB in malloc's arenas, 0.7 in `[heap]` and 0.9 of generated code. A program with
40,000 functions showed what the arenas hold: 461 bytes of records for each block, all in use. Nothing was left over from before.

| Bytes a block | Before | After |
|---|---|---|
| `blocks_`: a hash node of 176 bytes, now an entry of 128 in `PackedMap` | 187 | 144 |
| Edges, 1.56 a block: an allocation of 96 bytes and a pointer, now 72 in a `RecordSlab` and a pointer | 162 | 128 |
| `mt_targets_`: slots of 16 bytes at most half full, now 8 bytes at most three quarters full | 81 | 51 |
| The rest: code words, `code_index_` | 31 | 31 |
| Together | 461 | 352 |

`BlockEntry` went from 160 to 120 bytes: what few blocks have (inlined ranges, the stores that verification restores) moved behind a pointer.

Measured on a Ryzen 7 5800X3D with 8 threads and 316,000 blocks: the process uses 328 MB instead of 360. Translating is faster too, since a
publication no longer visits other entries: the program takes 0.57 s instead of 0.70 with one thread and 0.29 instead of 0.37 with eight (median of 7, in
turns). In a small Android session, the Zygote and microG's process use 285 MB together instead of 322 (three runs each). Firefox was not measured again.

What did not work:

- Slabs from an aligned `operator new`: glibc leaves almost 4 KiB beside each aligned page, which ate what the smaller records had saved.
- Entering multithreaded mode in the Zygote before it runs anything. In a program that forks four children with threads it saves two thirds (342 MB to
  121, with the new tables), because a child's first thread drops every translation made for one thread. Android's Zygote has had threads by the time
  it forks, so nothing changed there.

A helper still writes about 45 MB of the JIT's tables, new records and copies of shared pages together, in many small places: edges and their links, chunk
records, page flags.

## Loops that add, subtract or swap safely are one operation (2027-01-01)

Found with a profile of Umamusume's lobby (88 s, 997 samples a second): the hottest function with a name is in `libunity.so`, its job
queue, with 3.0% of all samples. It is mostly LDXR/STXR loops. FrostInst showed 87 x86 instructions for `ldaxr; add; stlxr; cbnz` in an app.
Of the 2,335 such loops in that `libunity.so`, 1,361 add or subtract, 109 swap, and about 500 compare first.

`translate_exclusive_loop` is the earlier `translate_exclusive_or` for more forms: ADD and SUB with a register or an immediate, a plain swap, and
STLXR. STLXR had been left out because the first version skipped the write when no bit changed. It always writes since, with a locked
instruction, which also keeps a later LDAR behind it.

A loop in C on a Ryzen 7 5800X3D, 2 million passes, the best of 5, ns a pass, the desktop in use:

| | One thread before | after | 4 threads, one word, before | after |
|---|---|---|---|---|
| add a register | 6.41 | 3.64 | 684 | 217 |
| add 1 | 5.58 | 3.68 | 674 | 215 |
| add 1, LDAXR/STLXR | 5.83 | 3.75 | 666 | 212 |
| set bits (one operation before too) | 3.97 | 3.80 | 235 | 229 |
| compare and swap (not changed) | 5.96 | 6.34 | 187 | 192 |

With 4 threads each on a word of its own, adding 1 took 5.74 and takes 4.26.

Tests: `jit_llsc_native` and `jit_memory_order` have new parts. Five planted mistakes were each caught by one of them: no version bump, no lock
prefix, a subtraction that adds, `m - old` taken for `old - m`, and a reservation left behind. QEMU 11.2.0 can't judge the
part with an undone write: it compares values only, and fails the older check for recycled nodes too. How much of the 3.0% in the game goes
away was not measured.

## Huge pages of the code buffer are made ahead of time (2027-01-01)

The code buffer has asked for huge pages since 2026-12-24. Where the kernel has none free, the first write to such a page makes it move memory about until it has one, or
gives up. With `defrag` set to `madvise` that happens only for memory that asked for it, such as ours. In a profile of Umamusume, single frames lost 164 and 57 ms of the main thread to
it inside a translation, and 87% of such attempts since the PC was started had failed.

The worker that recycles code chunks now writes to the next huge pages before a compiler gets there: a quarter of the code in use ahead, at least 2 and at most 16 MiB.

A program with two threads that calls 60,000 new functions (86 MB of code), while another one holds the free huge pages; five runs in turns on a 5800X3D with 32 GB,
longest call in ms: 336, 23, 13, 61 and 42 before, 0.4, 0.3, 27, 0.4 and 0.6 after. With huge pages to spare both builds are equally fast. What the 27 ms were is not known.
The pages come early, so a program with threads uses up to 2 MiB more at first, and at most 16 MiB more.

## Float loops compare again instead of saving the flags (2027-01-01)

The listing's loops with vector arithmetic (scale floats, dot product, mix sound) packed NZCV into memory on every pass, because the NaN test overwrites RFLAGS between the
counter's SUBS and the branch. The counter is still in its register, so the branch now compares again: one `test` for a SUBS in place with B.NE, the compare
itself otherwise. Faults, interpreter steps and a stopped loop recompute NZCV. The same holds for loops whose access has a gate compare, so copy loops in plain programs
save no flags either. Packed arithmetic also no longer evicts RAX, RCX and RDX when flags are pending; it uses none of them.

Instructions a pass in the listing with an app's settings: scale floats 24 to 17, mix sound 27 to 20, dot product 21 to 18; for a plain program 26 to 19, 31 to 24 and 23 to 20,
copy bytes 16 to 13, copy 32 bytes 28 to 25. None of the 305 entries got longer.

Nanoseconds a pass, medians of 9 runs in turns on one core of a 5800X3D, a browser open:

| Loop | Plain program | | App settings | |
|---|---:|---:|---:|---:|
| | Before | After | Before | After |
| Scale floats | 1.035 | 0.976 | 1.265 | 0.995 |
| Dot product | 1.017 | 0.980 | 1.033 | 0.987 |
| Mix sound | 1.440 | 0.992 | 1.312 | 1.025 |
| Scale floats, SUBS behind the store | 0.749 | 0.752 | 0.980 | 0.769 |
| Copy 16 bytes | 0.732 | 0.734 | 0.753 | 0.750 |

No game was measured.

`jit_nzcv_fault` has 13 float loops: every pass faults at its load or its store, with a signalling NaN in each pass or in none, and two more loops are stopped by a timer. The first version
missed three of four mistakes put into the code on purpose. FMUL and FMLA repair a NaN without the interpreter and never reached its step, and every counter ended at
zero. Now there are loops with FMAX and FMIN and counters that end below zero.

## Fewer writes around branches and returns (2027-01-01)

Found in the listing's `Allocate memory` entry, where 13 of the 16 memory writes were the JIT's own. Three causes, all general:

- **Flags a branch has settled.** Past `tst x5, #15; b.ne` or `cmp; b.ne` the result was zero, so NZCV is a constant. It is stored with one `mov`, where
  `push`, `cmc`, `lahf`, `seto`, the store and `pop` were. The same holds on the taken side of `b.eq`, and where a test wasn't zero and its mask leaves out the sign.
- **The pc on entry.** A block with an op that isn't plain integer code stored its pc on entry, in case it calls a helper. Reading the thread pointer, `CLZ`,
  `REV`, divisions, `CCMP` and the other integer ops never call one. This only ever was a guess about size: a block that does call gets the store behind its code.
  It saves work where the dispatcher enters the block and at register entries; a plain chained edge already went past a store nobody needed. The listing enters
  like the dispatcher, so its counts show more than a program gains. Blocks with floating point or vectors still make the store at a register entry.
- **The pc on returns and indirect branches.** It was stored before the lookup. Now only a miss stores it, as with direct exits.

Listing, instructions and memory writes with an app's settings: allocate 65 to 58 and 16 to 14, free 73 to 71 and 19 to 18, dictionary lookup 68 to 64 and
14 to 13. 23 of 305 entries got shorter and none longer.

glibc's `malloc(64)` and `free` in a loop, static, one thread, medians of 15 rounds in turns on one core of a 5800X3D with a browser open, per pair:

| | Time | Instructions | Stores | Cycles in user mode |
|---|---:|---:|---:|---:|
| Before | 11.66 ns | 212 | 55.4 | 60.6 |
| After | 11.06 ns | 203 | 52.4 | 57.6 |
| Regions, before | 8.72 ns | 161 | 44.7 | 47.4 |
| Regions, after | 8.70 ns | 156 | 44.7 | 47.2 |
| Native | 4.10 ns | 72 | 9.4 | 17.9 |

Most of the other stores look like guest registers, which a return has to leave in memory; they were not counted one by one.

Android's allocator, Scudo, in the `malloc` part of the Waydroid race's menu program, medians of 13 rounds in turns: 14.90 to 14.10 ms (5% less; single runs overlap),
and with regions 12.58 and 12.77, no gain. Waydroid was not run again. It calls a native x86 allocator there, where Bifrost translates Scudo.

`jit_nzcv_fault` has cases for both sides of the branch. It fails with a zero sum taken for equal operands, with the sign of a mask ignored, and with the sides swapped.

## A released code cache lost its compilers under a walker (2027-01-01)

`test_prctl` crashed once in 1,900 runs on two busy cores: `log_invalidation_for_compiles` read a null entry of `compilers_`. A guest thread that changes a mapping tells
every live instance, also a retired one, and walks its compilers before it takes the table lock. The reaper counts a thread inside a system call as past the old code, so it
can run `release_resources`, which deletes the compilers, in the middle of that walk. Both now hold `compilers_release_mu_`. Everything else of an instance is read under
the table lock. Since several threads translate at once (a0e4ecad, November 25).

With a 3 ms pause between reading the count and the walk, 133 of 400 runs crashed before and none after. There is no permanent test for it: it needs that pause.

## A late count kept a block in its first translation (2027-01-01)

CoreMark with 8 threads sometimes ran 1.3 to 9 times slower, with the same number of instructions. `ibs_op` samples of a run at 20,370 iterations a second had
83% of their load latency on two cache lines that all eight threads wrote: the entry count of a quick start block and the count of its branch.

The blocks count down without a lock. The thread that gets to 0 calls `carry_promote`, which swaps the count for 1 << 30 and took any old value above 0 to mean that
another thread had been first. But a thread that read the count a moment earlier can write a 4 over the 0 before the swap. Then nobody retired the block, and the next
try was a billion entries away. `count_loop` had the same test. Now only a count near `INT32_MAX`, the new mark, means taken (`take_spent_count`, Carry/HotSide.cpp).
The test dates from Lean first, Carry when hot (November 29), so Lean blocks could be stuck as well; quick start's were the ones seen.

8 threads, 26,000 iterations each, the builds taking turns on a 5800X3D, runs under 140,000 a second:

| | Before | After |
|---|---:|---:|
| Regions off | 6 of 38, slowest 85,351 | 0 of 36, slowest 166,800 |
| Regions on | 11 of 36, slowest 20,177 | 0 of 36, slowest 159,387 |

The medians are as before (171,972 and 174,059; 176,420 and 176,496). `test_late_count_still_promotes` writes the late 4 itself and fails without the fix; it covers quick start,
not Lean blocks or `count_loop`. No game was measured.

## FrostJIT 1.5.6 on frost-run (2027-01-01)

The tables in the README, with the programs, arguments and pinning of [December 29](#coremark-on-frost-run-in-several-threads-2026-12-29). Ryzen 7 5800X3D, governor and energy
preference on `performance`, the desktop idle: other programs took 0.2 to 0.6 CPUs. Three CoreMark rounds, taking turns, each run 11 to 17 seconds, all validated.

| Threads | Native | FrostJIT | With `BIFROST_REGIONS=1` | QEMU 11.2.0 |
|---|---|---|---|---|
| 1 | 38,544 / 38,575 / 38,725 | 21,341 / 21,362 / 21,393 | 21,599 / 21,663 / 21,702 | 9,472 / 9,519 / 9,544 |
| 4 | 151,989 / 152,014 / 152,737 | 59,224 / 83,710 / 84,717 | 84,877 / 85,141 / 85,218 | 37,922 / 38,015 / 38,339 |
| 8 | 296,696 / 301,061 / 301,913 | 161,158 / 162,037 / 163,225 | 156,694 / 165,115 / 166,558 | 71,963 / 73,514 / 73,568 |
| 16 | 398,567 / 409,152 / 411,107 | 176,316 / 181,147 / 181,534 | 182,754 / 183,655 / 186,336 | 80,319 / 80,460 / 81,101 |

The 59,224 with 4 threads was most likely [a block stuck in its first translation](#a-late-count-kept-a-block-in-its-first-translation-2027-01-01); it was not traced in that run. Don't read a gain over 1.5.4 into the table: native rose too, by 1% with one thread and
12% with 16, and the versions were not run in turns.

`bench_game`, five rounds of 3,000 frames on CPU 3, microseconds a frame, medians, the same checksum everywhere:

| Part | Native | FrostJIT | Regions on | QEMU 11.2.0 |
|---|---:|---:|---:|---:|
| Objects | 33.1 | 78.8 | 78.7 | 370.6 |
| Collisions | 141.3 | 337.0 | 337.2 | 2,066.1 |
| Animation | 31.2 | 94.3 | 94.5 | 3,483.1 |
| Script | 62.2 | 132.7 | 126.6 | 1,080.6 |
| Draw list | 61.0 | 139.2 | 136.4 | 278.8 |
| Sound and pixels | 17.9 | 42.6 | 46.3 | 568.4 |
| All | 346.4 | 825.0 | 819.6 | 7,857.3 |
| First frame | 328.5 | 3,084.7 | 3,099.8 | 8,538.5 |

Runner SHA-256 `dbacd98ea9364d779fc9ed191013d74729cb771288a83542cf44fccab8522110`.

## Copy loops keep their flags in the processor (2026-12-30)

A loop that copies memory has its counter's SUBS before the store and the branch after it. An unguarded store could already keep RFLAGS for a branch, but not one that moves its
pointer, nor one of a Q register, so such a loop packed NZCV into memory and tested it there on every pass. Both now keep them, and the pointer's ADD becomes a LEA. The fault exit
recomputes NZCV from the setter's inputs; undoing an in-place SUBS there no longer needs data TBI. Loops that start with a load of a Q register can leave the flags of the pass before
out of memory too (`plan_loop_nzcv`). Loops with FP or vector arithmetic, and accesses with a gate compare, are as before.

In the listing four entries got shorter and none longer: copy bytes 13 to 9 instructions a pass and copy 32 bytes 20 to 14 (app), hash of a string 15 to 12 and sum of integers 12 to 9 (hot).
Cycles a pass on a 5800X3D, medians of seven, runs of 128 passes: with app settings bytes 4.41 to 2.78, 32 bytes 4.54 to 3.36, sum 2.12 to 2.13; in a plain program bytes 4.43 to
3.16, 32 bytes 4.44 to 3.20, sum 2.23 to 2.19. No game was measured.

Checked: `jit_nzcv_fault` has eleven copy loops that fault on the load or the store of each of six passes, and runs again with a second thread. QEMU, the interpreter and eleven JIT setups
pass it; without the recipe in the vector fault exit, without undoing the setter, or without the flags on the way out of a stopped loop, it fails.

## A float becomes an integer in half the instructions (2026-12-30)

The listing showed FCVTZS with 19 instructions in a hot block and 9 in a new one. Lean and Carry compared the value with both ends of the range and with itself before
they converted it. Now they convert it first and test the result once, as quick start does: x86 answers a NaN and a value out of range with the smallest integer. The right
answer is then worked out after the block (`emit_f2i_saturated`). This covers all five rounding modes, signed and unsigned, from S and D into W and X. The forms with fraction bits or a
SIMD result (`FP_F2I_FIXED`) are as before.

One conversion in a loop on `frost-run`, a 5800X3D, medians of five, cycles a pass with the loop's own 2: FCVTZS W,S 5.1 to 3.2, to an integer and back 6.6 to 3.6, FCVTMS 5.1 to
3.1, FCVTZU W 6.2 to 3.2, FCVTZS X,D 5.4 to 3.0. A value that is too big takes 7.3 instead of 6.3 and a NaN 6.2 instead of 5.2. No game was measured.

`jit_fcvt_int` (it was `jit_fcvt_unsigned`) now has the signed forms too: 240,000 cases against integer arithmetic, and a loop with both kinds of values. QEMU, the interpreter and
six JIT setups pass it.

## The listing shows the instructions that run, also as in an Android app (2026-12-30)

The first version listed a block up to its last jump, with the slow ways that it jumps over: 119 instructions for taking a free lock, of which 72 run, and LD2-LD4 longer after
a change that made them run 10 less. The tool now runs each piece twice, the second time with the processor's trap flag set, and lists what ran, of a loop one pass. A third
column has the hot code with the settings of Bifrost's shared JIT in an Android app. Loops there were translated again at random moments, by the ticker that interrupts them; the
tool leaves it off, and fails should it ever step through a piece that was translated meanwhile.

Checked with `perf stat` on `frost-run`: a byte copy takes 16.03 instructions a pass (listed: 16), scaling floats 26.15 (26), copying 32 bytes 28.35 (28). The same listing 12 times,
four of them with every core busy.

## Atomic and conversion results stay in a register; structure loads skip the page flags (2026-12-30)

The first two items from the listing below. LDXR, STXR, CAS, SWP, the other LSE atomics and FCVT to an integer wrote their result to its stack slot, and
the next op read it back; now it stays in the register, as LDADD's did. LD2-LD4 looked up the page flags on every run, though their guard already
reads both ends of the span at fault sites. While software checks are off they now go straight to those reads. The listing of that day showed them 2 longer, as it counted the
skipped lookup.

One instruction in a loop on `frost-run`, a 5800X3D, medians of five, instructions and cycles a pass: LD2 .4s 43 to 33 and 9.1 to 7.6, LD3 .8b 95 to 85 and 19.5 to 19.3,
LD4 .8b 64 to 54 and 12.1 to 11.2, a free lock taken and released 85 to 81 and 22.2 to 21.3; FCVTZS and CASAL 2 instructions less and no change in cycles. No game was measured.

## A listing of the code the JIT makes (2026-12-30)

A slower lowering passes every test, and a race on a desktop can't show a few percent. FEX-Emu keeps the expected ARM64 code of its JIT in the tree
(`unittests/InstructionCountCI`, about 8,600 entries) and lets the diff show the cost of a change. `Tests/Host/frostinst.txt` is a small one of that kind:
302 entries, each with the code of a new and of a hot block. The single instructions come from a count of eight libraries of installed Android games (16.5 million
instructions, each library weighted the same): 202 forms make up 95% of it. The rest are short idioms and loops written by hand.

The instructions chosen don't depend on addresses, which are left out of the listing. Checked: the same listing 20 times in a row, six times at once, with every
core busy, and from a build with GCC 13 and binutils 2.42 in Ubuntu 24.04; all on one 5800X3D. The core of December 25 (Bifrost 2.4.0) differs in 242 entries, among them
the known gains: AESE and AESMC took 35 instructions in a hot block and take 12, a vector FCVTZS 27 and 12.

## Disk cache records are loaded in groups (2026-12-30)

Each cached block took a trip to the dispatcher, a claim, a file lookup, a read and an install: about 1.4 us, a fifth of a warm start of `dex2oat64` (52,000 blocks). In
such a run the next block asked for is the next record of the file 95% of the time. So a hit now loads what follows it too, up to 32 records, twice as many each
time the program goes on within 1 KiB of where the last group ended, and none after a jump. A group takes blocks of the last eight files the thread's compiler met.
A thread that finds another one loading the same blocks stops.

Android 15's `dex2oat64` compiling okhttp.jar with a full cache, one core of a 5800X3D with a game open, 24 alternating pairs: 311.4 to 292.4 ms of CPU time, -5.8%
(se 0.8). 85-88% of the blocks came in groups. With the records shuffled the difference was +1.4% (se 1.6, 16 pairs): no change that could be told from noise.

Checked: 147 fixtures give the same exit codes with the cache off, filling and reused (75,095 blocks loaded, 67,970 of them ahead); `jit_disk_cache_order` runs in order,
on four threads, with the code ahead rewritten and with its file cut short, 160 times. No game was measured. In Umamusume all cache work was about 0.3 s of the main
thread's 9.9 s (FrostJIT 1.5.3), so little can be gained there.

## Loops that start with a load stop saving their flags (2026-12-30)

A list or table search loads, compares and goes round, and every pass stored NZCV, because a fault in the next pass's load has to show it. Two earlier tries were
dropped ("NZCV in self-loops: tried and dropped", 2026-11-29, and the one of 2026-12-21). Now nothing is stored and the fault exit recomputes the flags from the
compare's inputs. To tell the first pass, whose flags are the entry's, it compares a pinned register that every pass moves by a constant with its copy in
`cpu.regs[]`, which is only written when the loop is left. The hot path pays nothing for that. A compare in front of an unguarded load and its branch is no longer
stored either, and the back edge is one `je` without tagged addresses too.

ns a pass on a 5800X3D, threaded, tagged addresses, `BIFROST_LAZY_TAG=1`, three runs each:

| Loop | Before | Now |
|---|---:|---:|
| Count bytes until a zero, 500 passes | 1.11-1.14 | 0.70-0.71 |
| Search a list, 400 passes | 0.60-0.81 | 0.47-0.48 |
| Search a list, 6 passes | 1.08-1.13 | 0.89-0.92 |
| Follow a chain | 1.26-1.36 | 1.18-1.20 |

Unity's linear search in Zenless Zone Zero (`libunity.so+0x616850`, 44% of a render thread in December) has the shape of the second row; the game itself was not
measured. A Google sparsehash lookup, as in il2cpp, takes 1-2% less (61.3 to 60.5 ns with 1,000 entries, 84.8 to 83.0 with 20,000, medians of six), and with regions
the small table shows no gain. CoreMark and the whole frame of `bench_game` are unchanged within noise.

The collision loop of `bench_game` gained 7-9% in a trial that left out the fault handling, but it follows a list without a counter, and its flags come from an FP
compare whose inputs are gone. It keeps storing them.

Checked: `jit_nzcv_fault` against QEMU, with faults on passes 0 to 5 of four loops and timer signals at a loop head. Taking out the first-pass test, the recompute or
the store on the way out each fails it.

## SHA-1 and SHA-256 through SHA-NI, and programs are told (2026-12-30)

SHA-1 and SHA-256 instructions stepped the interpreter. They are rows of `native_simd.txt` now (`Sha1`, `Sha256`), inline with SHA-NI and XMM0-2 as scratch, so the
vector cache takes them; without SHA-NI they call a helper. SHA256H and SHA256H2 each run both halves of the four rounds (two SHA256RNDS2) and keep one half of the
state. SHA1RNDS4 adds the round constant that Arm's Vm already holds, so it is subtracted first.

AT_HWCAP and the ID register named neither AES nor SHA, so BoringSSL and OpenSSL never ran those instructions, not even the native AES of the section below, while
`/proc/cpuinfo` did name them. All three now follow `frost::linux_hwcap()`, which replaces the constant `kLinuxHwcap`. It asks the host: without SHA-NI the helpers
hash 90 MB/s, less than half of BoringSSL's own code.

MB/s for 16 KiB blocks on a 5800X3D with a game open, one core, before and now:

| | SHA-256 | SHA-1 | AES-128-GCM | AES-256-GCM | AES-256-CBC |
|---|---|---|---|---|---|
| Android 15's libcrypto (conscrypt), two runs | 213, 152 / 1,177, 1,178 | 536, 386 / 1,192, 1,194 | 67, 65 / 1,375, 1,495 | 62, 61 / 1,127, 1,144 | |
| Debian's OpenSSL 3, one run | 228 / 1,066 | 572 / 1,112 | 107 / 1,356 | | 145 / 380 |

The bare instructions hash about 1,100 MB/s, 17 (SHA-256) and 10 (SHA-1) before, and 81 and 120 in QEMU 11.2.

Checked: the digests of "abc" and of a 16 KiB block against published values and Python; both libraries give the same output before, now and in the interpreter;
`boringssl_self_test64` passes in both engines and with SHA-NI and AES-NI hidden. `jit_native_simd_gen` has the ten instructions, and `sequence_fuzz.py` aimed at them
found nothing in 1,200 sequences, 900 each without the vector cache and with SHA-NI and AES-NI hidden, and 60 programs with loops. `test_cpu_features` compares the
three feature lists and fails on the build before. No Android app was run.

## The rest of the common vector instructions join the vector cache (2026-12-30)

`bench_game`'s sound and pixel part ran at 14% of native speed. Nearly all of it was the pixel loop: MUL by element and ADDHN were not in the vector
cache, so each stored all cached vectors and loaded its operands from memory. ADDHN also stored its result as two halves, which a 16-byte reload can't take from the
store buffer. A throwaway program asked `instruction_effects` about every vector instruction in libraries of seven Android apps and of Android itself. The
most common ones left out: USHL/SSHL, FCVTZS/FCVTZU, UMOV/SMOV and `INS d[1]` from a general register, TBL, ADDP, MVN/NEG/ABS/CNT/RBIT, the pairwise and across-lanes min and max,
SQADD and the saturating narrowing shifts, UABD, ADDHN, multiplies by element. They now work on cached registers with XMM0-2 as scratch.

Three groups stepped the interpreter and no longer do: AES (an old comment held that AES-NI can't express Arm's rounds; it can, with a zero round key),
SMOV of any lane but the first (the decoder table's guard let only lane 0 through) and TBL/TBX with three or four table registers.

`bench_game`, 5800X3D, medians of five runs in turn on a desktop in use: sound and pixels 140.9 to 56.0 us, the whole frame 1,139.9 to 1,030.6 us; the parts without such
instructions didn't change beyond the spread. ns a pass of a small loop around one instruction, before and now: USHL 2.26 and 1.15, FCVTZS 2.31 and 0.95, TBL 2.28 and 0.93,
ADDHN 5.65 and 0.93, SQRSHRN and SQRSHRN2 6.34 and 1.84, UMINV 32.5 and 0.95, UMOV with SMOV 46.6 and 1.43, TBL with four registers 68.3 and 2.10, AESE with AESMC 78.0 and 0.98.
No game was measured.

The table in the performance guide, measured again the same day as FrostJIT 1.5.5 on an idle desktop, four runs in turn on one core: native, FrostJIT, regions and QEMU 11.2 take
345.2, 846.7, 838.4 and 7,747.7 us a frame, and 18.1, 43.1, 46.8 and 572.5 us for sound and pixels: 42% of native, 14% before. A fifth round
is left out, because a game started during it. The Android build and Waydroid were not measured again.

Checked against QEMU 11.2 with `sequence_fuzz.py` aimed at these instructions: 6,600 straight sequences, 2,400 of them with random FPCR, and 390 programs with loops; 1,800 sequences each
with BIFROST_NO_AVX2, BIFROST_NO_FMA3 and BIFROST_NO_VEC_CACHE. The first run found AESE and AESD with key and state swapped, nothing after that. `jit_simd_base_forms`
has 49 more forms, and UMOV and SMOV of first, middle and last lanes of each size. The two tests of a stop at an interpreted step used AESE. They use SSHR .2d now, and each fails when its fix is taken out.

Still outside the cache: PMULL .8h, SSHL/USHL on bytes and halfwords, FCVTA*, the .2d integer conversions, SUQADD/USQADD, SQABS, SQSHL by immediate, SQDMLAL and SQDMULL. SSHR, SSRA and SRSRA
on .2d step the interpreter from inside it.

## A stop at an interpreted step met a store that was left out (2026-12-28)

The dead-store pass leaves out the first of two stores to a guest register when nothing between them can see it. It did not count vector instructions, but
one without a native form (AESE) steps the interpreter. A stop request at that step ends the block, and the rest runs from `cpu.regs[]`, where the first
value was missing. In OpenSSL's `aes_v8_ctr32_encrypt_blocks` that was the counter: one 16-byte block came out wrong. The pass now clears at every vector
op. The quick compiler (`find_dead_stores`) and `plan_carry_writes` did so already.

Found in Roblox on Idunn, which still lost its connection with the fix below.

Checked: `test_stop_between_two_writes` reads an old value in 100 of 100 runs without the fix, in the four configurations of `make test-frost-cpu`, and in none
with it; `make check` with the fixtures. The game's own copy of that routine, three threads: 4,420 and 5,341 of 4.8 million blocks wrong before, 0 in five runs now.
Speed, user cycles on a 5800X3D, medians of 6 runs: a float matrix product +0.9%, NEON bytes +0.2%, n-body -1.6%, a string search -0.8%, a mix of integers and
floats +1.0%. The first, third and fourth are within the spread of the runs. Bifrost's `make verify` has one failure, `jit_memory_order`: it is replayed there, which can't
follow its two threads. Without replay it passes 5 of 5 times.

## A stop inside an interpreted step lost a loop's last update (2026-12-28)

AESE has no native form, so OpenSSL's AES loop steps the interpreter four times a pass, with x2 (the key pointer) and w3 pinned. `emit_call_interp` stored
only the registers that were marked dirty. At the loop's first step x2 is marked clean, but the pass before has moved it on. When a stop request met that step, the step returned
at once, the block left without storing any register, and the loop went on with the old x2: one round key was used twice and one 16-byte block came out wrong.
The step now stores all pins first, as `emit_fp_interp_step` did already.

Found in Roblox on Idunn, whose network packets are encrypted with AES: one bad block, a failed decompression and a lost connection.

Checked: `test_stop_in_interpreted_loop` lost a pass in 98 to 100 of 100 runs without the fix, in the four configurations of `make test-frost-cpu`, and in none with it.
Not measured: the cost, up to nine stores a step.

## A native repair for FMLA and FMLS (2026-12-26)

A packed FMLA or FMLS with a NaN in any lane took an interpreter step. FADD, FSUB, FMUL and FDIV had a native repair since `b5d0216f`, which relies on x86 returning the first of
two NaN operands. With three operands the orders differ: Arm takes the addend's NaN first, and a new one for infinity times zero even if the addend is a quiet NaN. So
`emit_fma_nan_fix_body` works out the sum again and picks the lanes itself. A signalling NaN and FPCR.DN still step.

Cycles a point of a 4x4 matrix loop with FMLA by element, before and now, 5800X3D: 1,104 and 47 with a NaN in the matrix, 1,048 and 40 with a new one each time, 7.3 and 6.9 without a NaN (other build
options in "before", so no gain is claimed there). How often games meet this was not counted.

Checked: `jit_simd_fp_nan` with all triples of 11 special values in S and D, vector and by element, with FPCR.DN clear and set (33,917 checks, the same on QEMU; two deliberate mistakes fail it), also with the
repair inside the block; `make verify`; the 137 JIT, float, cache, thread and signal tests; 2,600 random cases, 80% of their vector words packed float operations and moves. Not run: the full suite on
this change, a game.

## Vector operations share NaN tests (2026-12-26)

One packed FMLA was about eight host instructions: three for its NaN test, the rest copies around it. `compile_packed_fp_group` tested two results together, but
only of FMLAs that stood side by side, and compilers put a MOV before and after each. Packed arithmetic and moves are now runs like the scalar ones, with Q loads and stores between them.

User cycles, Ryzen 7 5800X3D, one core, medians of 4 runs, regions off, before and now. "Native" is the same C for the host:

| Loop | Change | Against native |
|---|---:|---:|
| x = x * m + k on six vectors, FMLA | -22.6% | 2.5x to 1.9x |
| The same with FMUL and FADD | -17.7% | 1.9x to 1.5x |
| 4x4 matrix times points, FMLA by element | -14.4% | 1.8x to 1.5x |
| The same with FMUL and FADD (one build's runs 13% apart) | -26.4% | 2.8x to 2.0x |
| 128x128 matrix, one FMLA a pass | +0.9% (noise) | 5.5x (the host uses eight lanes) |

No change in the Box2D pile, the menu stand-in and the CoreMark-Pro parts nnet, linear_alg, loops and radix2: their float code is scalar. By a scan of the files, `libunity.so` of
Zenless Zone Zero, Umamusume and Subway Surfers has 76,000 to 82,000 packed Q operations each, 71 to 78% of them in groups of two or more; the scan doesn't know which of them run often. Mostly DUP and EXT end a
group there.

**NaNs.** The first version let the interpreter repeat a run. Umamusume's lobby makes vector NaNs all the time (see `b5d0216f`), so the cold path now repeats the operations natively. Cycles a point of the
matrix loop, before and now: 10.3 and 7.3 without a NaN, 56.2 and 56.3 with one in the matrix, 41.1 and 44.7 with a new one each time. With FMLA it is 7.3 and 5.7, but 1,136 and 970 with a NaN: each
FMLA steps through the interpreter, before this change too. The next section up changes that.

Checked: `jit_simd_fp_runs` (passes on QEMU; three deliberate mistakes, in the lanes, the restore and the fault exit, each fail it), `make verify`, the full suite with the JIT, and 2,600 random cases against QEMU, 80% of
their vector words packed float operations and moves, 1,800 with random FPCR and 800 as programs. Not run: a game.

## Regions from quick start's counts, and host returns (2026-12-26)

**Counting.** With regions on, `dex2oat64` on `service-art.jar` spent 554 ms translating instead of 397 ms: 3,429 blocks were translated only to count, half of them then once more as they had been.
Quick start's blocks now vote on their indirect branch as well, and a block whose path is known becomes a region in its first Carry translation. In the prototype 88
blocks were left that count.

**Host returns.** Beside a second thread the parser ran 12 to 15% slower with regions, on 7% fewer instructions: 19.4 million mispredicted host returns for 0.1 million. In
multithreaded code guest calls and returns are host calls and returns (`ReturnRing.cpp`). A region that followed a return out of its block took the pair off
without a host `ret`, so the CPU's return predictor stayed one entry ahead for good. Without the ring the same program was 16% faster than without regions. Tried, against regions off:

| Beside a second thread | As before | Never followed | No ring | Followed into long loops |
|---|---:|---:|---:|---:|
| Script interpreter | -12.3% | +0.3% | -19.6% | -18.5% |
| Parser | +9.9% | -2.9% | -8.0% | -4.6% |
| 1,024 small functions | +1.5% | +1.5% | +14.4% | +3.7% |
| Containers | +2.7% | +0.5% | +1.9% | -1.6% |
| Objects | -24.9% | -24.9% | -26.3% | -25.8% |

The last column is from another run. Asking only for a backward branch behind the return was not enough: Scudo reaches a shared tail through one, and that single place caused
half of the misses. `returns_into_loop` walks the likely path until it is back at the return address.

User cycles of the final build with regions on against off, before and now, Ryzen 7 5800X3D with other programs running, 8 to 16 runs each:

| Program | Before | Now |
|---|---:|---:|
| Parser, beside a second thread | +13.7% | -3.7% |
| Containers, beside a second thread | -0.1% | -7.2% |
| Script interpreter, beside a second thread | -19.5% | -19.5% |
| Objects, beside a second thread | -25.1% | -23.0% |
| 1,024 small functions, beside a second thread | +4.0% | +2.2% |
| `dex2oat64`, 0.3 s | +9.1% | +5.1% |
| `dex2oat64`, 1.5 s | +8.3% | +5.3% |
| `dex2oat64`, 6 s (4 runs) | -1.2% | -1.5% |

With one thread, where the ring is not in use, nine programs stay within the noise of the build before (menu stand-in -2.3%, script -22.3%, objects -30.4%, parser -12.1%, small
functions +3.0%, Box2D pile -0.6%).

Checked: `make verify`; the JIT, thread and signal tests with regions forced early, all 97; 1,600 random programs against QEMU forced early and 800 with regions at the usual
thresholds (the fuzzer has no indirect branches); with regions off, the same `code-shape` in 122 of 142 fixtures, the others vary between runs of one build. Not run: the full suite, the suite without the
JIT, a game.

## Quick start counts branches for Carry (2026-12-26)

With a clock in `translate_block`, quick start took 1.3 us a block (246 ns per guest instruction), Lean 5.2 us (982 ns) and Carry 19.8 us (1,180 ns). In `dex2oat64` Carry was
326 of the 466 ms of translating, and 43 to 47% of Carry's time in four programs went to blocks that had a Carry translation before: a block with exits was
translated with a profile, again without it, and once or twice more if a branch was turned round.

A quick start block ends at its first branch and counts its entries already, so one more `add` in the taken tail gives the branch's direction. Taking only the
direction from it gave a third to a half of the gain; leaving out the profile gave the rest.

User cycles on a Ryzen 7 5800X3D, disk cache off, regions off, against `c6880dc0`, medians:

| Program | Runs | Cycles | Instructions |
|---|---:|---:|---:|
| `dex2oat64`, `bouncycastle.jar` (0.3 s) | 12 | -14.2% | -10.5% |
| `dex2oat64`, `service-art.jar` (1.5 s) | 8 | -14.3% | -10.4% |
| `dex2oat64`, `telephony-common.jar` (6 s) | 4 | -10.2% | -4.5% |
| 1,024 small functions | 12 | -20.7% | -27.5% |
| Containers | 12 | -6.7% | -2.7% |
| Menu stand-in | 12 | -5.2% | -3.2% |
| Objects | 12 | -2.1% | -0.1% |
| Box2D pile | 8 | -1.3% | -0.3% |
| Parser | 12 | -1.2% | -0.5% |
| Call and list kernels (`menu.c`) | 12 | -1.0% | +0.2% |
| CoreMark | 8 | -0.9% | +0.7% |
| Script interpreter | 12 | +2.3% | 0.0% |

The interpreter's standard error is 1.0%; with the same instructions it had 80% more mispredicts, and the prototype read -1.1% to -0.2% there. The output of `dex2oat64` is
the same byte for byte. In the menu stand-in 185 blocks were profiled instead of 1,129, and translating took 35 instead of 55 ms. The prototype kept its gain in runs six to
eight times as long (menu stand-in -3.3%, small functions -16.8%), and beside a second thread was between -22.6% and +2.7%.

Regions now cost `dex2oat64` more in comparison, since they still count: 10%, 7% and 2% over the same build with regions off. The next section up changes that.

Checked: `make verify`; the JIT, thread and signal tests; 1,200 random programs against QEMU, and 1,200 more with regions forced early. Not run: the full suite, the suite
without the JIT, a game.

## Regions: which blocks and paths are worth it (2026-12-26)

A bytecode interpreter with six handlers behind a table ran 5% slower with regions, and 1,024 small functions with random branches 7 to 9%. Two causes:

- Every block ends at a backward branch, so none has counts. `stays_likely` took such a branch as even, and even was enough for the first one on a path: a
  region that came to the end of a loop went on along the way out. The interpreter's handlers became regions of about 3,800 bytes, of which 300 ran, and each pass
  left through an exit. A region now ends at a backward branch without counts. Following it back was tried too: fewer instructions, more mispredicts, no clear difference.
- The count towards a region (a vote per pass) and the translations around it cost more than the regions gave. Of 2,198 regions in the small functions 1,718 held
  nothing the block before didn't: one even branch left half of the passes, and the next branch ended the path. 1,537 more blocks were turned away for want of a
  usual target. Both are now known from the exit profile, before the count, and the count is 1,024 entries instead of 4,096. Never ending the count
  (`BIFROST_REGION_AFTER=2000000000`) cost that program 11.8%. Looking at the vote after 1,024 of 4,096 entries did no better than the shorter count.

User cycles on a Ryzen 7 5800X3D, disk cache off, four cores at a time, medians against regions off, 4 to 24 runs each. Standard errors 0.3 to 2%, 4.6% for the threaded row:

| Program | Before | Now |
|---|---:|---:|
| Script interpreter | +4.8% | -15.4% |
| Script interpreter, beside a second thread | +6.0% | -14.5% |
| Menu stand-in | -0.9% | -8.8% |
| 1,024 small functions | +8.7% | +2.7% |
| Objects | -31.8% | -31.1% |
| Parser | -10.1% | -9.0% |
| Call and list kernels (`menu.c`) | -12.8% | -11.4% |
| Containers | -1.6% | -1.6% |
| CoreMark | -1.7% | -2.5% |
| Box2D pile | -2.5% | -1.9% |

Regions add 31% to the generated code of the Box2D pile and 23% to the menu stand-in's, before 44% and 43%.

`dex2oat64` gains nothing, before or after: `service-art.jar` (1.5 s) +4.8% and +3.3%, `telephony-common.jar` (6 s) +1.4% and +2.0%, six runs each with a spread of 7 to 9%.
Its output has the same bytes in all three. Why it costs time there was not looked at.

Checked: `make verify`; the JIT, thread and signal tests with regions forced early (`jit_cache` fails that way by design); 2,000 random programs against QEMU
with regions forced early; with regions off, the same `code-shape` as before in 122 of 142 fixtures, the other 20 vary between runs of one build. Not run: the full
suite, the suite without the JIT, a game.

## Quick start on by default (2026-12-26)

`BIFROST_QUICK_START=0` now turns it off. User and system time on one pinned core of a Ryzen 7 5800X3D, 60 alternating rounds, off against on: a short BusyBox
script 77.4 to 58.0 ms, `jit_mt_compile` with one thread and 1,200 functions 57.2 to 43.9 ms.

`test-frost-cpu` then crashed. `read_code` copied words straight from the window after a look at the page flags, which stay as they are when a file behind the page gets
shorter. Quick start read every block that way since `0c6e7aa7`, so code on such a page raised SIGBUS in the JIT. `exit_flags_dead` had the same fault for a
jump to such a page, with quick start off too. `Memory::read_mapped_code` probes each page first; the callers already took false for an answer. No cost was
measured (ratio 0.996 and 0.997). `test_truncated_file` has both cases, and `test-frost-cpu` also runs without quick start.

Most blocks of a fixture run a few times, so with the new default the suite would have stopped testing Lean's code. `test_jit_quick_start.sh` runs every `jit_*` fixture
without quick start too, `test_jit_mt_publication.sh` has such a leg, and `sequence_fuzz.py` runs each case both ways. `jit_lazy_tag` and `jit_profiler` check Lean's
output and turn it off. `jit_mt_publication` now takes the flags that quick start stores at a loop's head.

Checked: `make verify`, the full suite with the JIT (492 tests), 2,400 random programs and 3,200 random sequences against QEMU without a difference, a microG launch.
Not run: the suite without the JIT, a game.

## Smaller disk cache records (2026-12-26)

A block loaded from the disk cache was two to three times as large as the same block compiled in place. A recording couldn't call code outside itself, so each
memory access, FP step and NaN repair carried its whole cold path, and each access kept its gate. In 40,000 records of Zenless Zone Zero, 52 to 54 of the 91 to 93
bytes per guest instruction were exits and cold paths. A JIT whose first block came from the cache also had no shared entry setup, so all of its blocks carried one.

Records now name the shared stub they call, and leave out the gates where a compile does. The cold stubs come before the first block. Bytes per guest instruction with
`BIFROST_CARRY=0` for CoreMark and the default for zstd, from `code-shape` in `-v`:

| | Compiled | Loaded, before | Loaded, now |
|---|---|---|---|
| CoreMark, four threads | 32.1 | 86.3 | 36.3 |
| zstd 12, four threads | 43.0 | 90.5 | 47.3 |

What is left are the edges, whose recorded form is longer, and register passing, the return ring and `BZHI`, which a recording still leaves out.
Zenless Zone Zero has not been measured with it.

## Regions: who votes on a usual target (2026-12-26)

The usual target of the indirect branch that ends a block was judged against all 4,096 entries of the block, also those that left through an exit before
the branch. With 60% of the passes reaching it and 83% of these going to one target, it counted as a branch that goes everywhere, for every block that holds it.
Now the passes that reach the branch are counted and only they vote. A block whose branch fewer than half of the entries reach still doesn't become a region,
which would end before the branch; it is marked, so that it doesn't count again.

`jit_region_vote` forms no region before the change and one after it. Ryzen 5 9600X, desktop in use, regions on, paired user cycles against the build before:
CoreMark 0.991 and 1.010 (24 rounds on each of two cores, standard errors 0.009 and 0.004; the old build against itself read 1.002 and 1.009), with the same 19
regions. `bench_sort` 0.995 (0.007), 21 regions for 20. `bench_dispatch` and `bench_fib` form the same regions. So nothing measured got faster.

Checked: `make verify`; 2,000 random programs against QEMU without a difference and the runner's JIT, thread and signal tests, both with regions forced early
(`jit_cache` and `jit_disk_cache` fail that way, before the change too). With regions off, 120 of 133 fixtures have the same blocks and bytes; the other 13 vary
between runs of the old build too. Not tested: that the mark stops the counting. Not run: the full suite, the Box2D and menu stand-ins, a script interpreter and any game.

## Quick start: smaller code (2026-12-26)

What fills a quick block is mostly what each block has once: the 10-byte pc constants and jumps of its exits, its faults and its promotion. They now share one
tail (`QuickCompiler::tail`), and the exits only say in EAX which way out they are. Results and flags that are overwritten before the block can be left aren't stored,
and an operand in no register is read from memory by the instruction that uses it.

Ryzen 5 9600X, one pinned core, a desktop and another build running (load 12 to 17), 48 alternating rounds with `BIFROST_QUICK_START=1`. The program has 12,000 generated
functions that call nothing. Medians, and the median of the paired ratios:

| | Before | After | Ratio |
|---|---|---|---|
| Code, 30,000 blocks | 6,099 KB | 5,246 KB | 0.86 |
| First pass | 33.6 ms | 35.1 ms | 1.02 |
| Best later pass | 0.65 ms | 0.53 ms | 0.82 |
| Whole run, user cycles | 405 M | 396 M | 0.98 |
| CoreMark, 4,000 iterations, user cycles | 789 M | 771 M | 1.00 |

An earlier run of 24 rounds read 1.01 for the first pass and 0.83 for the later ones. So translation did not get faster.

What a first translation spends outside the compiler was then cut. A block's words are read at once after one look at its page's flags, not each through a full access
check; the array for 64 decoded instructions is no longer cleared for each block; the compile times are taken only when statistics are on; and a small filter answers
most questions for a native libc routine without its lock. The last two help every tier. The same program in 87 rounds, paired: first pass 0.905 of the version above
(37.0 to 33.4 ms) and 0.926 of the version before both, whole run 0.933 in user cycles, the same code. What is left is mostly the hash tables of blocks and
back references and the dispatcher's miss path.

Tried and dropped: leaving out the flags that the code behind the exits overwrites (`exit_flags_dead`, as Lean does). It has to decode that code and record it for
invalidation, and made the first pass 10% slower for 0.3% less code.

Checked: `make verify`; with the switch on, `test_jit_quick_start.sh`, 1,600 random programs and 1,000 random sequences (200 of them vector) against QEMU without a
difference, and the runner's JIT, thread, signal, fork and exec tests. `jit_lazy_tag`, `jit_profiler`, `jit_mt_publication` and `fork_stuck_report` fail there, before the change too.
No game was run.

## CoreMark on frost-run (2026-12-25)

The README had this table until 1.5.4. CoreMark 1.0, GCC 16.2 at `-O2` for both architectures, static; the ARM64 file's own code is from `aarch64-linux-gnu-gcc`, linked
against musl because `frost-run` doesn't provide the system calls glibc's start-up needs. Three rounds, taking turns, CPU 3, governor `performance`, desktop in use
(load 1.2 to 1.5). Every run took over ten seconds, validated, and gave the same CRCs.

| | Runs, iterations/s |
|---|---|
| Native | 37,209 / 37,752 / 38,100 |
| FrostJIT 1.3.0 | 20,397 / 20,430 / 20,639 |
| With `BIFROST_REGIONS=1` | 20,968 / 20,974 / 21,715 |
| QEMU 11.2.0 | 9,205 / 9,211 / 9,307 |

In Bifrost the same file is faster: 22,447 and 22,043 against 21,053 and 20,134 on `frost-run`, in two short alternating pairs. The cause was not looked at.

## Quick start: more instructions (2026-12-25)

What ended a quick block or refused it, counted over dex2oat64, the menu stand-in and the Box2D stand-in: `MRS TPIDR_EL0` alone was 46% in dex2oat64 (the stack
protector reads it in nearly every function there), then `MOVI` 22% and `LDAR` 9%; in Box2D, scalar floating point. Added: `MRS` of the thread pointers and of constants,
`LDAR`, `SVC` (through one shared stub), `DMB` and `DSB`, `CLZ`, `RBIT`, `REV`, scalar moves, arithmetic, compares, selects and conversions of S and D, vector constants,
`DUP`, `UMOV`, `AND`, `ORR`, `EOR`, `BIC`, `ADD`, `SUB` and `CMEQ`, and B and H loads and stores.

Wall time, pinned, median of three runs, off against on:

| Program | Off | On |
|---|---|---|
| dex2oat64, apache-xml.jar | 569 ms | 374 ms |
| dex2oat64, okhttp.jar | 547 ms | 359 ms |
| dex2oat64, service-art.jar | 1,873 ms | 1,510 ms |
| Menu stand-in, first opening | 16.8 ms | 7.5 ms |

Against the first version, in user cycles on a busy PC (median of three): okhttp.jar 1,605 to 1,376 M, service-art.jar 7,082 to 6,744 M. The Lean blocks of service-art.jar fell
from about 6,600 to 2,514. The test of 24,000 integer functions and the Box2D stand-in did not change beyond their noise.

`STLR` is left out: it takes the exclusive monitor's lock.

Checked with the switch on: the 140 `jit_*` fixtures that need no arguments, again in three modes; against QEMU 4,000 vector and float sequences, 2,400 more with random FPCR,
600 programs with vector and float instructions and 600 integer programs, without a difference; 129 signal, fork, exec, syscall, thread and JIT tests, of which the three
named below still fail by what they expect. `jit_mt_publication` now gets past the signal trampoline. With the switch off, `make verify`.

One game, Subway Surfers, run by the user for 5:25 with it, regions and the disk cache on: 154 FPS, no frame over 71 ms. Six more launches (on, off, off, on, on, off; regions
on, disk cache off), timed from the launch by 416 log lines that all six share: 410 of them came sooner in each of the three launches with it than in any without it, none
the other way round. Around ten seconds in it is 13% or 1.1 to 1.6 s ahead (one step: 7.40 to 7.89 s against 8.66 to 8.77 s). Recordings of the frames alone did not show
it: they begin with the first frame, and the hitches while loading are as long as before. From a loaded game on, two recordings of 36 and 39 s are the same (163 FPS). Not
measured: with the disk cache on, which is this game's default.

## Quick start (2026-12-25)

A rematch with xef 12 times slower on new code showed what a first translation through the IR costs: 4.3 us and 32 bytes an instruction there, against a tier of
xef's that has no IR. `BIFROST_QUICK_START=1` adds such a tier (`Compiler/QuickStart.cpp`), off by default.

Same build, off against on, one pinned core, Ryzen 7 5800X3D:

| Program | Off | On |
|---|---|---|
| 24,000 new functions, first pass | 205 ms | 67 ms |
| The same functions, eighth pass | 6.2 ms | 2.7 ms |
| Menu stand-in, first opening | 17.0 ms | 9.7 ms |
| Menu stand-in, later openings | 1.06 ms | 1.07 ms |
| dex2oat64, apache-xml.jar (wall) | 564 ms | 397 ms |
| dex2oat64, okhttp.jar (wall) | 557 ms | 386 ms |
| dex2oat64, service-art.jar (wall) | 1,896 ms | 1,582 ms |

CoreMark and the Box2D stand-in stayed within their noise, and every output was the same. In the first test the tier makes 63,000 blocks of 7.4 instructions and 21
bytes each instruction. What is left there is mostly not translation: publishing a block, its hash tables and the dispatcher. xef needs about 15 ms.

The first version of the shared exit that promotes a block did not leave the next pc in RAX. Bifrost's loop did not notice; `jit_mt_publication` did.

Checked with the switch on: all 141 `jit_*` fixtures as new code only and promoted after 32 entries, 2,100 random programs and 3,200 random sequences (integer groups)
against QEMU without a difference, and the runner's JIT, thread, signal, fork and exec tests. Three of those fail by what they expect, not by a result: `jit_lazy_tag`
counts Lean's late tag strips, `jit_profiler` reads the register allocator's log, and `jit_mt_publication` wants the signal trampoline and a split loop in one block each and
the NZCV store that Lean leaves out before a loop's head. With the switch off, `make verify` passes and a program's blocks come out with the same sizes as before. Not
tested: a game, vector sequences in the fuzzer, and the disk cache together with it beyond three runs of the menu stand-in.

## 2.4.0 against the released 2.3.0 (2026-12-25)

Both built the same way on one PC (Ryzen 7 5800X3D), default settings, paired alternating runs, user cycles of the whole run. Standard errors in brackets.

| Program | Cycles | Instructions |
|---|---|---|
| dex2oat64, service-art.jar | -15.1% (0.4) | -0.8% |
| dex2oat64, core-icu4j.jar | -21.7% (0.3) | -2.8% |
| Box2D stand-in, 200 steps | -22.6% (0.5) | -23.5% |
| Menu stand-in, Android mode | -3.1% (0.7) | -3.7% |

A pair of lock and unlock on a free Bionic mutex: 22.5 to 7.0 ns. Bionic's `sincosf`: 19 to 10.5 ns. No game was compared.

## x29 and x30 within a one-byte offset (2026-12-25)

What fills the 64-byte lines of code that really run, in the menu stand-in in Android mode (95% of samples in 175 KB): the lines hold 69% code that runs, 23%
that doesn't. Of the bytes that run, 34% load and store guest registers, 27% are the guest's own work, 18% guest memory, 4% long constants (most of them in the
single-threaded table lookup, which games don't use). 11.0% were instructions with a 4-byte offset into `CPU`, nearly all for x29 and x30, which
function entries and returns save and restore.

They now lie right after x25, and `jit_stop_pc` and `jit_call_depth` behind the registers. The 4-byte form is down to 1.6% of the bytes that run, all code
together is 2.1% smaller, and instruction cache misses fell 4% in the menu and in dex2oat64. Cycles, paired: the menu -0.5% (standard error 0.3) and -1.2% (0.4) in two
runs; the Box2D stand-in +0.7% (0.4) and +0.2% (0.3); dex2oat64 +0.3% (0.3) on service-art and +0.1% (0.3) on core-icu4j. One build against
itself read +0.5% (0.6). So a small gain at best. The interpreter costs the same.

Making the same code bigger on purpose (4-byte offsets where one byte is enough) cost 1.2 to 1.4% cycles for the first step and 2.2 to 2.3% for the second, whose hot
lines were about 5% more: shrinking hot code by a few percent can't bring much more than that.

Checked: `make verify`, 33 signal, debugger, thread, fork and exec tests, the 73 JIT tests with regions forced early (`jit_cache` fails there with and without this
change and passes at the defaults), the C API, 1,920 random programs against QEMU without a difference, half of them with regions. No game was run.

## Whole loops as one region, tried again (2026-12-25)

In a Melon Sandbox recording with a burning pile, and in the Box2D stand-in, about 45% of the main thread is in loops made of several blocks. A region was allowed
to repeat when its path comes back to its start, pieces of loops could become regions, and the conditional branch that ends a block was counted
while the block counts towards a region. Without that count nothing knows the side a loop's back edge takes, and most of these regions ended there.

Loops held whole went from almost none to 15% of the time, with the same simulation result in every run. Against plain regions, 500 steps, paired: -2.6% cycles
(standard error 0.6) and -1.1% (1.0) on two cores; with 200 steps, where compiling weighs more, -0.5% (0.75). x86 code grew by 26%. Not kept.

The loops are long, but few passes run: `b2Distance` makes 2.8 passes a call, `b2TimeOfImpact` 1.0. State held across the back edge then saves little. The hottest
whole loop, SolveTOI's scan of a linked list of contacts, has most of its samples right after its loads. So the share of time in loops says nothing about this
idea without passes per entry.

## Guest accesses inside runs of float math (2026-12-25)

After the runs below, NaN tests were still 7.8% of the x86 instructions in the hot code of the Box2D stand-in and the copies for a repeat
4.6%, with 1.9 operations to a test. A run ended at every guest access. Now it goes on, and the access's fault exit repeats the
operations before it. That gives 2.2 operations a test: 1.1% fewer instructions. Cycles: 0.7 to 1.9% fewer with
`BIFROST_REGIONS=1` (14 alternating runs), and no clear change with regions off, the default (8 runs: +0.2% for the calmest three, -1.6%
for the middle one); another game was open. The profile was taken with regions on. Expected were 5 to 9%, from a profile that counted what follows an access as the test's cost.

What ends the runs in the hot code now: a load into a register the run used 24%, no third place for an old value 19%, a compare 11%,
a third untested result 11%, a conversion between single and double 8%. None of these was tried.

`jit_fp_runs` does each access with a good and a bad address; without the repeat in the fault exit 624 of its cases fail.
Checked: `make verify`, 32 float, guard, fault and disk cache tests, 7,200 random float sequences and 1,920 programs against QEMU. Not run:
the full suite and any game. `make verify` fails on 976bd930, the commit of the section below: `frost-run` delivers no signals, and
the test's faulting part has to be left out there (`no-fault`).

## Runs of scalar float math, compares with selects, Bionic's sincosf (2026-12-25)

Start: Melon Sandbox at 3 frames a second after a nuke. The recording showed no stall, only Box2D: 66% of the main thread, and 12.5% in `sincosf`.
A stand-in was built from the public Box2D 2.4.1 (260 jointed bullets thrown together, 250 steps of 1/50 s). By sampled x86 instruction, 3.5% of its
time was float arithmetic, 18.7% cleared the bits above results (`xorps; movss`), 13.5% tested each result for a NaN, and 8% took compares through
NZCV in memory.

| Box2D stand-in, regions on | ms a step |
|---|---:|
| Before | 12.3 |
| Runs with one NaN test, results in place | 10.8 |
| Compares that feed selects | 10.4 |
| Pair loads into XMM registers | 9.9 |

Regions off: 12.1 before, 9.9 after. The hot loop of `b2Distance` went from about 60 x86 instructions a pass to 30. QEMU takes 85 ms a step in an
earlier build of the test. Small loops, two runs each: rotation -52%, scaled sum of doubles -33%, culling -25%, clamped audio mix about -12%,
a loop that makes only NaNs -18%, dot product unchanged.

Tried and dropped: STP of S registers straight from XMM registers (no gain).

`sincosf`: 21.4 ns a call before, 9.7 with the emitted entry, about 4 on the host.

Checked: 28,800 random scalar float sequences and 1,920 programs against QEMU, half of them with random FPCR (`sequence_fuzz.py` with its pool
narrowed to these words), `make verify`, the float tests, and the disk cache. `jit_fp_runs` fails with each of four deliberate faults: saved values not
restored, bits above an operand ignored, NZCV not stored, a pair load that writes its first register early. Not run: the full suite and any
game, so the gain in Melon Sandbox isn't known.

## Regions as an option (2026-12-24)

The version set aside on 2026-12-22 (it gained 0 to 5% and cost the script interpreter 8%) was measured again on code closer to a game: a
stand-in for the menu of Zenless Zone Zero, which clones, connects, searches, lays out and drops 420 objects of 60 kinds. Half its time is in 93 pieces of
code; in the recorded menu it was 122. There the old version saved 8% of the time per menu, and 14% with the address checks of Android apps. It was brought to 2.4.0
and improved, and is off unless `BIFROST_REGIONS=1`, as the maintainer decided.

Same build, regions on against off, Android mode, after warm-up:

| | x86 instructions per menu | Time per menu |
|---|---:|---:|
| As brought over | -8.0% | -9.1% |
| Without tests at followed calls, folded returns, late constants | -16.5% | -12.1% |

The times of this table were taken while a game ran and are noisy; alone on the machine the first version took 0.947 ms against 1.095 (-13.5%). CoreMark-PRO as a whole: +0.2% with the first
version, short jobs +3 to +5%, all results correct.

The committed build, menu stand-in in Android mode, 5 runs each: 1.190 ms before, 1.144 with the switch off (-3.9%, from the tests that followed calls no longer make),
0.983 with it on (-17.5%, and -14% against off); x86 instructions of the whole run -2.3% and -15.2%.

In the game itself, one run of the first version: the same menu reopened in 407 to 435 ms (seven times) against 442 to 473 (four times) without regions. The window sizes
may have differed, so that is no proof. The code sampled in those pauses is 2.9 times as large, most of it exits; the 64-byte lines really seen
running grew by 8%. The optimized version has not run in a game, and the script interpreter was not measured again.

Found on the way:

- A block went on past an `ISB`. A region then ran its old copy of a function that another thread had rewritten (`jit_return_ring`, 2 of 10 runs). Every
  block ends there now, with regions or without.
- A followed BLR left `ir_block.return_pc` set, so the end of the block put a wrong pair on the return ring. It crashed only with several threads and
  code above 2 GiB; `long_after_call` in `jit_return_ring` catches it.
- A chain edge between plain blocks can run past a `jit_stop_pc` that names real code. That is older than regions, and Bifrost never sets such a pc.

With the switch off the code is what it was, except for the two tests that a followed call and its return no longer need (`keep_stop_apart`) and the end at an `ISB`. Checked by
comparing blocks, guest instructions and bytes of 433 small programs with the build before: with Carry off 347 are identical, with followed calls off 345. The rest differ by
one block at an `ISB`, or have threads, signals or timers and vary between runs of one build too.

## Short loops with their body twice (2026-12-24)

In the Zenless Zone Zero recording of the section "The four changes below in a game", the thread that feeds the graphics card spent 25% of its samples in
integer loops of up to 12 instructions that branch to their own start, the main thread 2.5%. Two loops of `libunity.so` (6 and 4 instructions) had 11% and
7.6% of that thread, with 11 and 15 samples in the entry code against 20,000 to 28,000 in the body: they run for hundreds of passes or more. Every pass paid for a
stop check and, in most of them, an NZCV save that only a fault handler could see.

Making the check cheaper gave nothing: a loop of this size costs by its number of host operations, so one compare less or a trapping load
in its place timed the same. Two passes for one check and one save did. Nanoseconds a pass, Ryzen 7 5800X3D, 400 passes a run, tagged addresses on as in Android
apps, best of 14, same build with `BIFROST_NO_LOOP_COPY=1` for "before":

| Loop | Before | After | After, untagged (before) |
|---|---:|---:|---:|
| Unity's search (7 instructions) | 0.70 | 0.58 | 0.47 (0.70) |
| Sum of 64-bit values (4) | 0.70 | 0.59 | 0.47 (0.69) |
| `strlen` by bytes (2) | 0.47 | 0.37 | 0.25 (0.30) |
| Linked list (3) | 1.16 | 1.15 | 0.92 (0.92) |

At 3 and 8 passes a run nothing got slower beyond the noise. The first version copied every short loop at once and made dex2oat 0.56% slower (standard error 0.28, 27
pairs) with 0.9% more mispredicted branches: its short loops run for a few passes. With the measured choice the difference is 0.2% (standard error 0.2, 48 pairs) and
the mispredictions are level.

The same loop code took 0.70 or 0.93 ns, and `strlen` 0.47 or 0.70, depending only on where it lay against the 64-byte cache lines. Loops that ticks
found running now start on a line; the "before" figures above are the well-placed ones.

Not done: leaving out an NZCV save when the code after a block overwrites the flags past a load or store. A handler for a fault in between would see old flags, and
dex2oat showed no gain (-0.6%, 12 pairs, pairs from -2.4% to +0.7%).

Not measured in a game yet, and not on other processors. Checked with the tests named in `Source/FrostJIT/AGENTS.md`, and with 3,600 random programs with every
short loop copied. Three broken versions (two source ranges, no single step at a stop address, no save of the previous pass's flags) each fail one of them.

## Free Bionic mutexes without Bionic (2026-12-24)

The section below found 420 x86 steps for a lock and unlock pair of a free mutex in a game. In a loop over one mutex, called through the PLT,
`emit_native_mutex_entry` brings a pair from 418 to 146 x86 instructions: the average of the three types, with the loop and the PLT stubs, from
`perf stat` on runs of two lengths. Times on one thread, Ryzen 7 5800X3D, best of 11 rounds of 400,000 pairs, same build with
`BIFROST_NO_NATIVE_MUTEX=1` for "before":

| Mutex type | Before | After |
|---|---:|---:|
| Plain | 22.5 ns | 7.7 ns |
| Recursive | 37.8 ns | 8.6 ns |
| Error-checking | 37.9 ns | 8.6 ns |

A pair in a game costs more than in this loop, where all the code and the mutex stay in the first-level caches. Not measured in a game yet.

Only a mutex that nobody holds or waits for is taken this way. A second lock by the owner was left to the guest because the game hardly ever does it, and
`pthread_mutex_trylock` because it was not among the hot functions.

The host knows the two functions by a hash of their code without link-time addresses. There are two versions so far: LineageOS 22.2 and Bifrost's own build
with the fast time conversion share one, the `android-15.0.0_r1` prebuilt is the other. Both were read against `libc/bionic/pthread_mutex.cpp`.

Checked with `Scripts/Android/test_android_native_mutex.sh`: all types, private and shared, six threads on one mutex, condition variables, timed locks, a
mutex at an odd multiple of 4 and across two pages, read-only, unmapped and `PROT_NONE` memory, and a hook written over the function; with the entry on, off, with checked accesses, without
the return ring, and in the interpreter. Ten broken versions of the entry and its recognition all fail it. Not covered: memory protection that changes between
the instructions of one call.

## The four changes below in a game, and what is left (2026-12-24)

Zenless Zone Zero 3.4.0, Ryzen 7 5800X3D, kernel 7.4, 23 minutes in one session with an empty disk cache: a map, the city, puzzles, a hard battle and a light one, without a
crash. The user saw no frame above 50 to 60 ms in the city. No run of the older build in the same places, so nothing here is a before-and-after figure.
IBS op and fetch samples and hardware counters of the running game, user code only; the recording itself costs some speed.

- 0.1% to 0.2% of the main thread's returns were mispredicted, and 1.2% of its branches. The front end was stalled for 30% to 36% of its cycles.
- 95% of the main thread's samples were in translated code. `jit_fp_record_step` had 0.5% in the hard battle.
- In the hard battle the main thread used a whole core (3.8 billion cycles a second).

Shares of samples taken by time, main thread and the thread that feeds the graphics driver, light battle:

| Work | Main thread | Graphics thread |
|---|---:|---:|
| Guest registers read from and written to memory | 32% | 18% |
| Stop checks (epoch loads, compare, branch) | 1.7% | 7.5% |
| NZCV saves (`lahf`, `seto`, store) | 2.5% | 6.5% |

70% to 98% of the stop checks were on self-loop back edges. In Unity's linear search at `libunity.so+0x616850`, 44% of the submit thread's steps, a pass is 12 steps: 5 of the loop, 4 of
the stop check and 3 of the NZCV save. The save is there because the loop starts with a load (`scan_loop_carried_flags`): a fault there has to show the flags of the pass before.

Bionic's `pthread_mutex_lock`, `pthread_mutex_unlock` and `MutexLockWithTimeout` had 4% to 8% of the main thread's samples in the city, 7% to 10% in the puzzles and the hard battle
and 0.7% in the light one. In the hard battle that was 747,000 lock and unlock pairs a second on that thread, 420 x86 steps each for about 111 guest instructions, and 422,000 pairs in the
city. They were free: of about 54,000 samples in these functions one was on a path that waits. They go the long way (`MutexLockWithTimeout`) because their type is not the plain
one, though the owner hardly ever takes a lock again. The section above is the answer to that.

**A trap in reading such a recording:** the recycler reuses code memory, so one address belongs to several blocks over time. `perf` names it after the wrong one. Take the last line of
the perf map that covers the address, from a copy of the map made when the recording ended.

## Long constants are loaded once (2026-12-24)

Counted on the running path of the same 34,034 blocks: 141,003 long constants, 13.1% of its bytes. 23,655 loaded a value that a register still held. The
optimizer turned every read of a known guest register into a constant of its own, so an `adrp x8` that was also stored to x8 was loaded twice within two instructions. Equal long
constants are one vreg now (Pass 1.6).

The return address of a followed call was the same case, and slower than its size suggests. Above 2 GiB it went on the return ring in two halves, and the
RET read it back as one value, which the CPU cannot forward from two pending stores. The push takes x30's register now, or its memory.

Hot blocks translated from the files on disk, without running them. The return address is not in these numbers, because no followed call was formed there:

| Library | Blocks | Double loads | Running code |
|---|---:|---:|---:|
| `libil2cpp.so` | 17,432 | 12,197 to 31 | 5,665 to 5,532 KB, -2.4% |
| `libunity.so` | 15,804 | 2,463 to 82 | 4,366 to 4,340 KB, -0.6% |

Of the Unity blocks 2,305 shrank and 649 grew, by 1.7 KB in all. A call of a five-instruction function in a loop, code at 0x7345678000, Ryzen 7 5800X3D, three alternating
runs: 5.2 to 2.95 ns. A tree of seven calls, 16.0 to 16.5 before and 15.7 to 16.0 ns after. At low addresses nothing changed. The slow push was
part of the direct jumps and return ring below and was never released.

`dex2oat64`, user cycles, alternating runs: `service-art.jar` +1.8% (eight pairs, 7.71 to 8.30 billion before, 7.87 to 8.24 after), `core-icu4j.jar` -0.6% (three pairs), instructions
+0.1% and +0.03%. So no gain there. For a game, see the first section.

Not done: 25,263 constants lie within 2 GiB of one a register holds, where a 7-byte LEA would do (-0.7% of the running code). x30 lies outside the 256 bytes that RBX reaches with
a short displacement (-1.2%).

## One NaN step for the whole JIT (2026-12-24)

In 34,034 blocks that the main thread of Zenless Zone Zero ran in a battle (37.3 MB, 1,095 bytes per block), the interpreter step for NaN results was 24.3% of
the bytes: 33,292 copies of about 272 bytes each. 1,138 blocks had ten or more. The packed NaN repair before it was another 3.6% (11,340 copies of 120 bytes).
Both together had 0.1% of the samples.

A copy stored and reloaded every cached vector, pushed nine registers, called the interpreter and checked the PC, with only the register numbers
changed. The step is a call to one stub now, followed by a `StateRecord` with those numbers. The repair is a call to a second stub.

Size, 15,804 of those blocks (the ones in `libunity.so`), translated from the file on disk without running them, against the build before the shared step: 12.47 MB
to 9.22 MB, 26% less. 2,854 blocks changed, the largest from 18,237 bytes to 5,115. 667 grew, by 3 KB in all. The older build also lacks the two changes
of the next section, which do not matter for the size.

| One vector or scalar operation, Ryzen 7 5800X3D | Before | After |
|---|---:|---:|
| `fmul`, ordinary numbers | 0.7 ns | 0.7 ns |
| NaN repaired | 1.4 to 1.6 ns | 2.3 ns |
| NaN stepped by the interpreter | 45 to 56 ns | 57 to 77 ns |
| `frecps` helper | 28 ns | 38 ns |

Two versions were rejected. With the record directly behind the call every return was mispredicted, and a step took 8 to 13 ns longer. With the repair in
the C++ part it took 22 ns, and Umamusume needs it in every pass of a bone loop.

Speed, a made-up program that calls float functions in a shuffled order, user cycles, median of four alternating pairs: 100 functions -1.5%, 1,000 functions +2.5%
(inside the spread of 3.45 to 4.47 billion), 3,000 functions -8.1% (6.50 to 6.88 before, 5.98 to 6.31 after). The front end was stalled for 50% of the cycles
before and 47% after in the last one, so most of that waiting has other causes. For a game, see the first section.

Recorded blocks of the disk cache keep the long form, because their code cannot call into the JIT of another process.

## Stores that read first, and a recycler that did not let go (2026-12-24)

Both come from one recorded Zenless Zone Zero battle (Tracy and `perf`, 18,133 frames, 1,461 of them 25 ms or longer).

**Stores no longer read their destination.** Vector stores of several registers read the first and last byte of their span first, so that a page lost
to a shortened file faulted before the instruction had done anything. Unity adds an offset to index buffers with LD3, ADD and ST3, straight into
graphics memory; those reads were 16% of each job worker's time in the battle. The stores are fault sites themselves now (rule:
`Source/FrostJIT/AGENTS.md`). A faulting store changes no register, and the step repeats the ones before it. `stp q0, q0`, which `memset` uses, also lost
a second bound check. Loads still read both ends first. Nanoseconds per pass on a Radeon RX 7600, best of 40 passes over 1 MiB:

| Loop, destination | Before | After |
|---|---:|---:|
| LD3, ADD, ST3 (48 bytes), ordinary memory | 12 | 12 |
| the same, write-combined system memory | 273 | 12 |
| the same, memory on the card | 2,411 | 12 |
| `stp q4, q4` (32 bytes), ordinary memory | 1.8 | 1.1 |
| the same, write-combined system memory | 245 | 1.3 |
| the same, memory on the card | 2,381 | 2.8 |

**The recycler lets go when someone waits.** In the battle's two recycling rounds the main thread waited for the table lock 694 and 634 times, most of
a slice of 512 blocks each time (median 0.32 and 0.47 ms), 167 and 263 ms in all. It translated 361 and 317 blocks in these 248 and 300 ms, against
326 and 225 in the whole second before, so part of the cost of a round is hot code that has to be translated again; that part is still there. A waiter
counted only once it slept, after 20 us of spinning, so the recycler often took the lock back at once. Waiters now count from the first failed try, a
hold ends after the step in which one appears (16 blocks), and the recycler waits until those threads have had their turn. Three more places had the
same fault: `lease_mutex_` during the edge sweep (all five threads of the test stood still for 107 ms), two plain shared locks (call targets, the
invalidation filter), and the edge target sweep, which kept one shard for up to 4.5 ms and now goes round the shards.

The test is a loop of 100 hot and 40 new functions every 16.7 ms beside four threads that translate all the time, 256 MiB cache, 8 s, three
alternating pairs. Time lost to frames over 16.7 ms: 215, 94 and 122 ms before, 49, 8 and 9 after; longest frame 89, 63 and 122 ms before, 41, 21 and 26
after. With twelve busy loops beside it: 11, 11 and 14 ms lost before, 2, 15 and 3 after. The price is a longer round (about 115 ms before, 160 to 330 after, with
four threads publishing without a pause). `jit_mt_compile 8 12000 2` at 8 and 32 MiB took the same time within its spread. For a game, see the first section.

## Direct jumps between blocks, and guest returns as host returns (2026-12-24)

Sampling mispredicted instructions (IBS, `dex2oat64`) put 40% of all wrong guesses on the indirect-branch lookup, wrong 41% of the time, and 27% on the
`jmp [r11]` between linked multithreaded blocks, wrong 16% of the time although its target almost never changes. A host `ret` was wrong 1% of the time.

- **Direct jumps.** A multithreaded edge is a `jmp rel32` whose 4 bytes are rewritten in one store inside an aligned quadword. AMD64 manual volume 2, 7.6.1,
  allows that for code other CPUs run and names a branch offset as the example; HotSpot patches its calls the same way. Until now the target sat in a data word.
- **Return ring.** A guest call pushes its return pc and enters the callee with a host `call`; a RET whose target matches the newest pair leaves through a host
  `ret`. The pairs sit in a 4 KiB ring in the frame. Any other RET takes the lookup as before.

Ryzen 7 5800X3D, kernel 7.4, one core per run, every build in every slot and on every core, user code only; +- is two standard errors, and the two copies of the
old build differed by 1.0% and 3.3%:

| Against 1feb277a | Cycles | Mispredicted branches | Mispredicted indirect jumps |
|---|---:|---:|---:|
| `service-art.jar`, both | -14.5% +- 1.2 | -28.1% | -74.1% |
| `service-art.jar`, direct jumps only | -10.9% +- 1.1 | -20.1% | -50.8% |
| `service-art.jar`, return ring only | -3.6% +- 1.1 | -4.3% | -13.5% |
| `core-icu4j.jar`, both | -21.5% +- 3.3 | -33.9% | -73.7% |

`dex2oat64` wrote identical files with both builds. Passed: the 74 JIT tests, 66 of them again with a 1 MiB code cache, `make verify` (123 differential, 21 threaded,
1 active-optimization) and 720 random programs of `sequence_fuzz.py --programs --max-length 24` (seed 1224).

A loop-free tree of forward calls now runs without a poll, since neither its calls nor its paired returns have one; it ends by itself. **Not tested:** Intel
CPUs, hosts with user shadow stacks (the ring stays off there) and kernels without `membarrier`'s core-serializing command.

**Found and left alone:** with `BIFROST_NO_CHAIN_SKIP=1` a callee that rewrites the instruction it returns to runs the old one once, and a guest jump to pc -1 matches
an empty slot of the lookup table and faults in the host. Both are older than this change.

## One entry setup per JIT, and huge pages for the code buffer (2026-12-24)

Both came from checking AMD's Zen 2 and Zen 3 optimization guides (56305, 56665) against a recording of Zenless Zone Zero, where the main thread
waited for code 40% of its cycles. Measured with `dex2oat64` compiling two of Android's jars on a Ryzen 7 5800X3D, one core each, every build in every
slot and on every core, cycles in user code; +- is two standard errors. No game was run.

**Huge pages.** 90% of the samples in the 3,000 hottest blocks sit in 1,194 pages of 4 KiB or 63 of 2 MiB, and the first-level iTLB has 64 entries. The buffer
kept the host's THP setting, so a host set to `madvise` ran it from 4 KiB pages. It now asks (`host_pages_huge`). A `madvise` host was imitated with
`PR_SET_THP_DISABLE` and `PR_THP_DISABLE_EXCEPT_ADVISED`:

| Cycles against THP `always` | `service-art.jar` | `core-icu4j.jar` |
|---|---:|---:|
| `madvise` host, before | +2.9% +- 1.0 | +7.8% +- 2.7 |
| `madvise` host, after | -0.2% +- 0.9 | +0.1% +- 2.7 |

Asking didn't change the first-touch time of a buffer on a host with THP `always` (longest 256 KiB chunk 0.12 ms). A host short of free memory was not tried.

**Entry setup.** Each block began with 44 bytes that save registers, make the frame and load RBX and R10, though blocks jump to each other past
them. `emit_entry_setup` now writes that code once per JIT in front of the first block, and `call_block` enters through it. Instruction cache misses fell by 3.3% and
2.8%, instructions by up to 0.4%; cycles didn't change measurably (0.7% +- 0.9 and -0.4% +- 2.6 in favour of the new build).

**Tried and left out:** moving each block jump's way back to the dispatcher to the end of the block (cycles +0.8% and +1.1%, op cache misses +5% to +7%), an
`int3` behind each block jump (instruction cache misses +12% and +20%), and starting blocks on a new 64-byte line (-1.1% +- 0.9 and -1.7% +- 2.7, about the size of the
difference between two runs of one build).

## Reciprocal estimates, their steps and UADDLV of bytes are native (2026-12-23)

Zenless Zone Zero called the `Reciprocal` helper 314,000 times a second on its main thread and the `AcrossLong` helper 233,000 times, 0.5 ms of a 17.2 ms
frame together. Operands sampled from the running game (36,428 calls): FRSQRTS `.4s` 61% and FRSQRTE `.4s` 31%, ordinary numbers in every lane 99.8% of the
time; FRECPS and FRECPE `.4s` 7%, with a zero lane in two of three. FPSR.IXC and DZC were set on all four threads and FPCR was 0. `AcrossLong` was UADDLV of
`v.8b` in every sample, which is how a popcount ends.

- **Steps.** `2 - n*m` and `(3 - n*m) * 0.5` with one fused operation. A result below 2 in magnitude (exponent bit 30 clear) excludes NaN, infinity and overflow, and
  the halving is exact for it. Almost every step is inexact, so the native form runs only once FPSR.IXC is set, when it has nothing to report, and not
  under FPCR.FZ, where a subnormal input sets IDC.
- **Estimates.** Arm defines them as 1/x or 1/sqrt(x) at the middle of an interval, rounded to 8 fraction bits. `vsqrtps` and `vdivps` at that middle, rounded by
  an integer add, give the same value in every rounding mode, without a table.
- **The other lanes** go to the cold step, which for this kind now calls the helper and not the interpreter.

Ryzen 7 5800X3D with the game running beside it, two runs each:

| Loop | Before | After |
|---|---:|---:|
| Normalize a float4: FRSQRTE, two FRSQRTS, multiplies | 122 to 123 ns | 9.8 to 10.2 ns |
| Reciprocal: FRECPE, one FRECPS | 59 to 63 ns | 3.8 to 4.1 ns |
| Popcount of 64 bits: CNT, UADDLV | 54 ns | 4.6 to 4.8 ns |
| Normalize, every lane zero | 145 to 146 ns | 165 ns |
| Reciprocal, every lane zero | 53 to 54 ns | 71 to 72 ns |

Checked against QEMU, results and FPSR: both estimates over every sign, exponent and leading 9 fraction bits with four patterns below them, and random, special and
cancelling step operands, in eight FPCR settings with four starting FPSR values; the same with AVX2, FMA3 or the vector cache off and from the disk cache. 4,800
random sequences of these with integer SIMD (`sequence_fuzz.py`, all FPSR bits) had no mismatch. `jit_simd_recip` gained the corpus with IXC set; four deliberately
broken builds fail it. The game has not been measured on this build. Scalar forms still take the interpreter; none was in the profile.

## Two libraries no longer share indirect-branch slots (2026-12-23)

A profile of Zenless Zone Zero's city had the main thread in `run_block` 258,000 times a second, of which 5,500 were system calls. The rest were misses in
the indirect-branch table, which was at its full 65,536 slots. The slot was the low 18 PC bits, libraries are mapped at aligned addresses, and so hot
functions of `libunity.so` and `libil2cpp.so` replaced each other for good: 0x7345701848 and 0x7485581848, for example. Of 33,356 sampled misses 96% had a rival
in their slot. The dispatcher took 1.5 ms of a 17.2 ms main-thread frame and 3 ms of a late one, the largest single part of the difference between them.

The slot is now `(pc ^ (pc >> 16))` on the low 32 bits, masked as before (`IblTable::slot`), which is two more instructions and 5 bytes in every probe. Replayed on
the sampled misses, the share with a rival falls to 19% (against the hot code) or 59% (against everything in the table, much of it stale). Shifts of
12 to 20, the full 64 bits and an add did no better.

Ryzen 7 5800X3D with the game running beside it, the build before against this one:

| Program | Before | After |
|---|---:|---:|
| 512 functions in each of two mappings at equal offsets, called by turns | 38 to 47 ns a call | 12.6 to 13.0 ns |
| The same with a second thread (MT probes) | 42.5 to 43.4 ns | 11.2 to 12.0 ns |
| The same, one mapping shifted by 32 bytes (no shared slots) | 12.5 to 12.9 ns | 11.9 to 12.5 ns |
| Only calls and returns between three functions, six pairs | 3,341 M cycles | +2.1% (-0.4% to +2.6%) |

`bench_directbl`, `bench_dispatch`, `bench_fib` and `bench_sort` moved by -2.1% to +2.6%, inside their run-to-run spread. The game has not been measured on the new build.

## Exclusive pairs are translated, and most vector NaNs stay out of the interpreter (2026-12-23)

A profile of Umamusume's lobby (IBS on the running game, 144,818 main-thread samples) put about 4% of the main thread in the interpreter, from two
places: the LDXP/STXP loops of `libunity.so`, which were never translated, and a bone loop whose unused fourth lane holds a NaN, so that its
packed FMUL took the interpreter step on every pass.

LDXP and STXP now use `LDXR_FAST` and `STXR_FAST`: width 8 for W registers, width 16 for X registers with `LOAD_PAIR_HI` and `STORE_PAIR_HI` for the
upper word. The 16-byte store is one `lock cmpxchg16b`, which needs RBX, so RSI holds the CPU pointer across it. Without CMPXCHG16B, or misaligned,
the store is stepped in the interpreter as before. The C helper `jit_stxr` was the first choice there. It doesn't leave the block when its access
faults, and `jit_llsc_native` crashed on it. Single exclusives have the same weakness, but no translated one gets there: they always have the native form.

For packed FADD, FSUB, FMUL and FDIV, `emit_packed_nan_fix` clears the sign of a NaN made from two numbers and commits the native result. Only FPCR.DN,
or two NaN operands with a signalling second one, still take the step. FMLA/FMLS, min/max, FABD, FMULX, square roots, scalar operations and hosts without
the vector cache are unchanged.

Ryzen 7 5800X3D on the performance power profile, six alternating runs each, the commit before against this one:

| Loop | Before | After |
|---|---:|---:|
| LDAXP, two ADDs, STLXP, CBNZ on one thread | 71 to 83 ns | 8 to 9 ns |
| 16 vector instructions modelled on the bone loop, NaN in one lane | 239 to 292 ns | 11 to 16 ns |
| The same without a NaN | 5.4 to 6.0 ns | 5.3 to 6.0 ns |

The commit message gives higher numbers for all three, measured on a power-saving profile. Both are loops on their own. The gain in the game has not been measured, and 4% of its main thread is the most it could gain there.

`jit_llsc_native` gained pairs (values, aliases, XZR, four threads, faults) and `jit_simd_fp_nan` every pair of 11 special values with FPCR.DN clear and
set. Both agree with QEMU. Six of seven deliberately broken builds fail them. The seventh drops the alignment test, and there the host fault is
recovered with the same result. `sequence_fuzz.py --programs` now generates LDXP/STXP loops.

## Loops add up in one float register (2026-12-23)

A loop like `s += a[i] * b[i]` computed each sum in XMM0 and moved it back (`xorps; movss`, or `movq` for a double). That move waits for the sum and
the next pass waits for the move. The in-place FMA of 2026-12-17 needed a write earlier in the same block to know that the bits above the
accumulator are zero, and a loop with one update per pass has none. `vec_cache_may_enable` now also takes that from the loop's own last write, and
the entry tests the bits for the first pass (`vpsrldq; vptest; jne`). FADD, FSUB, FMUL and FDIV use the same path. They had no in-place form.

A failed test retires the block, and its next translation copies as before. Running only the first pass the old way was the first idea. It needs either
a second copy of the body or an interpreted pass at every such entry, and none of the programs below ever failed the test.

One pass of the emitted plain sum, copied into a C program and timed at 16 code placements, Ryzen 7 5800X3D: single 0.918 to 0.690 ns (median), double
1.351 to 0.687 ns. A few placements stay at 0.90 ns, so one run of one binary can show almost no gain. Loops of one or two passes: no clear change.
Four passes: FMA 6% faster, a plain sum about 5% slower at the one placement tried.

User time against the build before, alternating pairs, one thread. "Loops" is how many loops were compiled in place; no entry test failed.

| Program | Loops | Change (median) | Range |
|---|---:|---:|---|
| CoreMark-Pro `nnet_test`, 6 pairs | 5 | -12.5% | -14.6% to -11.2% |
| CoreMark-Pro `loops-all-mid-10k-sp`, 6 pairs | 12 | -4.2% | -5.2% to -2.9% |
| `bench_matrix`, 6 pairs of 0.05 s | 2 | -10.6% | -15.5% to -1.8% |
| CoreMark-Pro `linear_alg-mid-100x100-sp`, 9 pairs | 2 | +1.0% | -1.6% to +4.8% |
| CoreMark-Pro `radix2-big-64k`, 6 pairs | 1 | +0.2% | -1.8% to +1.5% |

`jit_fp_accumulator` gives the same results on QEMU, the interpreter and the JIT. Five broken builds each fail it: no entry test, a test that skips bits
63:32, no restore before the NaN step, a wrong operand for a swapped addition, and a swapped subtraction.

A throwaway fuzzer ran random loops of scalar and vector operations over special values, rounding modes and early exits, and compared all 128 bits
of eight registers with QEMU: 14 seeds, 98,000 runs, no difference. The build without the restore differed on each of the eight seeds it was given.

CoreMark `-O2` is unchanged (0.0%, 6 pairs, -1.5% to +1.1%). Passed: `verify_jit` (122 differential, 20 threaded), `test-frost-cpu`, `test-frost-run`
(110 fixtures), the effects and include checks, 135 `jit`, `fma`, `simd`, `fp`, `fcvt`, `neon` and thread entries (`jit_mt_publication` timed out while other
jobs filled the CPU, and passed twice alone), and `sequence_fuzz.py` with random FPCR. Not run: the full suite, games, Android apps, another CPU.

## Single-threaded loops read a page that a request locks (2026-12-22)

The epoch poll of 2026-12-18 cost CoreMark about 5% (measured by removing it: -4.9% cycles) and was what 2.1.0 lost against 2.0.1. A backward
edge of single-thread code now loads from a page behind the code buffer and jumps. A request (`jit_request_preemption`) protects the page, the load
faults, and `redirect_memory_fault` goes on at the edge's own exit (`Runtime/PollPage.hpp`). HotSpot stops its loops this way, and ART's implicit suspend check
is a load that faults. The alternatives measured: comparing a flag near the code gave -1.5%. Rewriting the back edges on a request was not tried;
QEMU gave up unlinking its blocks from signal handlers in 2013 (378df4b2) because it raced.

Cycles, one thread, Ryzen 7 5800X3D, random placement of every block, against the epoch poll:

- CoreMark `-O2`: -3.3% (27 rounds, 95% -3.9% to -2.7%), instructions -5.6%. 2.0.1 in the same rounds: -3.0%.
- A mix of integer, float, byte and carry loops: -3.5%; with a timer set to 1 ms -2.5%, to 100 us -1.8%.
- Four larger programs (objects, containers, parser, a script interpreter): between -0.9% and +1.6%, 20 runs each, no clear change.
- A stop costs about 7 us more (two `mprotect` calls and a fault).

What still compares the epoch: a recording for the disk cache, a JIT without fault sites (`BIFROST_JIT_SOFTWARE_GUARD`), the chain slots under
`BIFROST_NO_CHAIN_SKIP=1`, more than 64 JITs in a process, and `BIFROST_NO_POLL_PAGE=1`.

The first `PollPage::detach` waited until no request was running anywhere, which three threads that never stop requesting kept from ever happening. It now waits only
for requests that were already at its slot. `frost_cpu_api` found that, and it fails when a request does not protect the page, when `detach` does not
unregister it or does not wait (every run), and when the dispatcher unprotects the page after looking for requests (9 of 10 runs).

Passed: `make verify` (121 differential, 19 threaded, `frost_cpu_api` also with `BIFROST_NO_POLL_PAGE=1`); the full suite on a display build without a display, 462 with the
JIT and 414 with `--no-jit`, 5 skipped for want of a window; a loop mix under a 20 us to 100 us timer, with forks, against QEMU; 10 million stops at random moments;
SIGINT and SIGTERM on a spinning program; the disk cache on and in `verify` mode. Not run: games and Android apps, another kernel or CPU, a signal while a
guest callback runs above live generated frames.

## FrostJIT.hpp in parts (2026-12-22)

The header still held everything (2,925 lines), three weeks after the first split (2026-11-29). Its state is now in one struct per subject, which
`FrostJIT` inherits as it does `LeanPrescan`, so no member was renamed: registers, dispatch caches, allocator, register passing, deferred exits, vector
cache, recording and chunk recycling. The table records (`BlockEntry`, `MtEdge`, `EdgeTarget`, `RegPass`, `CarryProfile`) are types of the namespace.
`FrostJIT.hpp` has 1,857 lines: the tables, their locks and the method declarations.

- `DispatchCaches` is a unit of its own with a `.cpp`; it no longer needs `FrostJIT`. `sync_dispatch_cache` stays in the class because it also registers the thread
  with the profiler.
- Only this compile's register-passing state moved. The published tables (`reg_pass_`, `reg_stubs_`) stay with the other tables, which the first split had
  given as the reason to wait.
- The x86 emitters were left. About 70 of 84 need only the code buffer, but `emit_byte`, `emit_u64` and `emit_call_abs` reach the core's growth count, the recording
  log and the block's call-out flag. A class of their own needs those three untangled first.

The generated code is the same, checked as in the section below against the build from before both changes. 206 of 245 programs gave the same blocks outright
(245,512 blocks). Those 206 were run in eight more modes: Carry from the first entry, no Carry, no chain-skip, leaf inlining, no optimizer, no
chaining, slow stores and `BIFROST_JIT_VERIFY`; 189 to 197 were the same outright (three hit the 12-second limit without chaining). Eight programs that differed were run ten times on
each build: all vary on the old build too, and each gave some outcome on both. One program ended with another exit code once with slow stores. The script did
not print which; it did not happen again in 2,394 runs of each build.

Compile cost over both changes: +1.0% instructions, cycles +0.5% where the old build differs from itself by 0.7%. CoreMark: instructions +0.01%, cycles 0.0%.

Passed: `verify_jit` (121 differential, 19 threaded), the core checks (`test-frost-cpu`, 109 fixtures on `frost-run`, effects, include check), 73 `jit` entries and 32
thread, fork, futex and signal entries. Not run: `--no-jit`, a build with a display, games, Android apps.

## translate_block in stages (2026-12-22)

`translate_block` was one function of about 1,890 lines whose locals reached from the decode loop to the table entry. It is now a list of stages
in `Compiler/BlockCompiler.cpp` (1,977 -> 630 lines); `BlockBuild` holds what one stage leaves for a later one. The decode loop went to
`BlockFormation.cpp`, where its twenty private variables are the members of `BlockFormer` and each way to take an instruction (inlined leaf, followed
jump, vector select, exclusive OR) is a method. The entries and loop pins went to `BlockPrologue.cpp`, the exits, cold code and table entry to
`BlockEpilogue.cpp`, and the scans that were still inline to `LeanPrescan.cpp`. The record of a block the interpreter runs was written out twice and is now one function.

The generated code must not change, so two builds, before and after, logged every block they published: its bytes with host addresses masked, its
entry and slot offsets and its flags. Of 245 guest programs 196 gave the same blocks in one run each (245,578 blocks); the other 49 use threads, timers or signals
and vary by themselves. Over three runs those had 557 blocks that only one of two sets from the old build held, and 500 between old and new. The
same with `BIFROST_CARRY_AFTER=0` (197 the same; 468 and 475), `BIFROST_CARRY=0` (199; 413 and 398) and `BIFROST_NO_CHAIN_SKIP=1` (189; 831 and 900).

Compiling costs about 1% more instructions in programs that mostly compile (0.5% to 1.2%; the old build against itself 0.0%), spread over the calls between
stages; cycles moved 0.1%, less than the old build against itself (0.7%). CoreMark: instructions +0.01%.

Trap met on the way: a mask for `mov reg, imm64` alone reported a difference in every program. `movabs eax, [epoch]` embeds an address too, and the
globals move when the program file changes size.

## A constant is loaded by the op that needs it (2026-12-22)

`fold_ahead_kind_` guessed, before a block was compiled, which constants the next op would take as an x86 immediate, so that the `mov` for
them could be left out. Its guards had to match those of eight kinds of consumer exactly, and comments warned that a mismatch would read garbage. That was no
longer true: `ensure_vreg`, `load_vreg_to_reg`, `force_vreg_to_reg` and `force_two_vregs_to` all rebuild a constant from `jit_consts_`. With thousands of wrong
guesses forced on purpose, 268 programs gave the same output and `verify_jit` passed.

The guess was also often wrong the harmless way. A constant that was not read by the very next op, or that a memory store took as an
immediate, was put in a register nothing read: 22,000 times over those programs, 55,000 with `BIFROST_CARRY_AFTER=0`.

Now an `IMM` emits nothing, and the op that reads it takes an immediate or loads it there. The scan is gone (about 100 lines of `translate_block`).
Two things had to go with it:

- `ensure_vreg` puts the constant in the register its own hint names and keeps the op's hint for the op's result. The first version did neither, and
  SHA-512 took 1.5% more cycles.
- A block with a `BRCOND_SKIP` (leaf inlining, off by default) could have loaded a constant only inside the skipped region. Such a block is not
  optimized, so no scratch value outlives its guest instruction, and it can't happen.

Over the 268 programs 7,845 blocks got shorter, by 76,604 bytes, and 11,589 with `BIFROST_CARRY_AFTER=0` (91,922 bytes). Some grew, mostly by a few
bytes. The largest steady growth, 70 bytes in BusyBox, is in its side exits, where a register written late now has a longer offset; its hot path got shorter.

Cycles, with every block moved by a random 0 to 63 bytes in both builds (mean, two standard errors): zstd -6 -2.4% (1.6), CoreMark -0.3% (1.2),
bzip2 -2.1% (2.2), gzip -2.2% (3.5), SHA-512 -1.8% (3.9). Only zstd is clear of the noise. With the blocks where they happen to fall, CoreMark measured 1.5% slower,
though its hottest blocks are the same code: judge a change of this size with the placement randomized. No game was measured.

## Asking the translator what the interpreter steps (2026-12-22)

`instr_will_call_interp` tells the block splitter and the two loop scans which instructions end up as an interpreter step. It was a
hand-written copy of the translator's rules, and the copy was wrong. Over 100 million random words it called scalar `FABD` and the
scalar `FCVTZS`/`FCVTZU` with a float register as destination fallbacks: its half-precision test looked at bit 23, which these forms always
set, and came before their own tests. A block with three of them was split, and a loop with one was not kept in one block.

It now translates the word into a scratch block and looks for `CALL_INTERP`, so there is no second list. The splitter counts what it
has translated and asks ahead only for a block that already has two fallbacks. The loop scans ask only once they have found a loop, because the
answer takes a translation of every word and most scans find none. Whole short runs (CoreMark, zstd, BusyBox) take about 0.1% more instructions.

- The narrowing shifts with 64-bit source lanes (`SQSHRN` and its family) were refused in the emitter, where the question can't see it. The
  translator gives them to the interpreter now.
- `BIFROST_FP_NATIVE_GATE` is gone. It only changed the old list, never what was translated.

Two hand-written loops on the frost-run build (Ryzen 7 5800X3D): a search that stops at the first pair of floats too far apart went from
0.34 s to 0.28 s, and a sum with four `fabd` per pass from 0.35 s to 0.22 s. `FABD` is rare in the one large library that was counted (411 of 1.65 million
instructions in Android's `libhwui.so`), and no game was measured.

## One table for what each IR op does (2026-12-22)

A field of an IR instruction holds a value, a guest register's number or a vector register's number, depending on the op, and
which ops write a register, fault, read NZCV or are plain integer code was listed again in most passes: there were 29 switches with a dozen or more
ops, in 15 files. `IR/Ops.def` now has one row per op with those facts. It also makes the enum and the names, so an op can't be added
without its row. The optimizer, the pin, register-passing, NZCV, frame and vector-cache planners and the profiler ask it. Switches that say
what one emitter can do stayed.

Ten ops that nothing built are gone (`CLS`, `RBIT`, `REV16`, `REV32`, `TST_ZERO`, `CSINC`, `CSINV`, `CSNEG`, `BFM`, `EXTR`), and so is the
FP form of `LOAD_REG`/`STORE_REG`, which about 60 places checked for. `aux` is no longer scanned as a vreg; it never held one.

Three things came out of it:

- The optimizer read V1 as X1, and the 1 that marks a mid-block exit in `aux` too. So it kept what was left of a dead store to x1 when a later op
  read v1 or left the block, and `scvtf s0, s0` kept a dead store of x0 alive. The code was right, only longer.
- The scalar FP cache's own list left out that `FP_I2F_FIXED` writes its register. With `BIFROST_NO_VEC_CACHE=1`, a scaled `scvtf`
  late in a loop was lost at the next pass if an instruction before its reader took the interpreter: 2487.5 instead of 1256.1875 (QEMU).
  The default configuration doesn't use that cache. `jit_scvtf_fp` has the loop, and `make test-frost-effects` runs it that way.
- `scan_covered_guards` stopped at a `ROR`, for no reason. It looks past one now, so where every access keeps its check, a load and a store
  of one address with a rotate between them check it once (the CRC loop in bzip2).

A loop that writes NZCV with `msr` before anything reads it no longer stores its last flags at the back edge (`jit_msr_nzcv`), and
`sink_flag_setters` also moves a compare past a `GUEST_PC_IMM`, which only a block recorded for the disk cache has.

Generated code was compared block by block with the revision before, over 268 runs of the JIT fixtures, small programs, zstd, BusyBox
and CoreMark, with fixed guest addresses and host pointers masked:

- A control build with the first two old behaviours put back gave the same bytes in 243 runs (210,375 blocks). The rest: 22 runs that
  also differ between two runs of the old build (threads, timers), one that differs only in a host pointer the mask missed, the `scvtf`
  store and the `msr` loop. `BIFROST_CARRY_AFTER=0`, `BIFROST_NO_VEC_CACHE=1`, `BIFROST_ENABLE_LEAF_INLINE=1`, `BIFROST_NO_CHAIN_SKIP=1` and
  `BIFROST_JIT_VERIFY=1` gave the same picture; the last one also shows the `ROR` change, in bzip2 and SHA-3.
- In the build itself 286 blocks got shorter, by 3,983 bytes in all, and 1,822 with `BIFROST_CARRY_AFTER=0` (17,838 bytes), where one
  block of `test_prctl` grew by a byte. Whole short runs take 0.1% to 0.2% fewer instructions, translation included.

Games, Android and the full suite were not run.

## The decoder refuses what Arm leaves unallocated (2026-12-22)

An audit of the IR layer found no wrong result in its passes, but the decoder in front of them ran many invalid words as the
instruction next to them. The worst were atomics, whose `o3:opc` field was never checked:

- 9 (FEAT_THE's `RCWCLR`) equals `kAtomExclusiveOr`, the IR's own fused loop, so the JIT set bits in guest memory.
- 11 indexed past a table of x86 opcodes in the emitter. The JIT ran an invalid instruction and the host process died.
- A `W` bitfield with a bit position above 31 trapped in the interpreter and ran in the JIT.

`decode()` now holds the allocation rules of the data processing, load/store and atomic groups, and the interpreter's own bitfield
check is gone. Every word with `Rd = 1`, `Rn = 2` was tried, and again with registers 0/31 and 30/5:

| `Rd = 1`, `Rn = 2` | Accepted before | Accepted now | Newly refused |
|---|---:|---:|---:|
| Data processing | 764,194 | 513,399 | 250,795 |
| Loads, stores and atomics | 721,920 | 457,918 | 264,002 |

A Galaxy S24 FE (Exynos 2400e, Linux 6.1) raised SIGILL on every newly refused word but 12,288. Those are `STGP`, which is part of
FEAT_MTE; Bifrost doesn't advertise that. It ran every word still accepted but 3,072 per register choice: pair loads with
`Rt == Rt2`, which Arm leaves to the CPU. Branches and system instructions were not part of this sweep.

In 251 million words from 1,863 ARM64 files (15.2 million different ones), nothing in real code was newly refused. The words that
were sit in data inside code sections or in fixtures that test for the trap.

The IR validator no longer rejects `FCVTAU`: ties-away rounding is valid for the unsigned form too.

## Shorter access to guest state and a smaller return lookup (2026-12-21)

In Umamusume the main thread waited for code 26% to 31% of its cycles, with 34 to 39 L1 instruction cache misses per 1,000
instructions. Calibrated IBS samples ruled out address translation (the code is on huge pages), and the hottest cache lines
were dense (about 54 of 64 bytes run in the hottest 64 KB), so the cost is the amount of hot code. About 43% of the hottest
512 KB loaded or stored guest state, much of it in the 7-byte form, because RBX pointed at x0 and an 8-bit displacement
reached only x0 to x15.

- RBX now points 128 bytes into `CPU`, and `jit_stop_pc`, `jit_call_depth`, `jit_ibl_table`, `jit_epoch_seen`, `nzcv_host`,
  `pc` and `sp` sit in front of `regs`. Those fields and x0 to x25 take the 4-byte form; x26 to x30 take the long one.
- The indirect-branch lookup lost its tests for the call depth, a missing table and `jit_stop_pc`. The table a CPU is bound to
  carries them now: an empty one during nested calls and replay, and the thread's own without the stop pc.

| Old build to new build, Ryzen 7 5800X3D | CoreMark `-O2` | Java test |
|---|---:|---:|
| Cycles | -0.1% | -3.6% |
| Instructions | -1.7% | -4.2% |
| L1 instruction cache misses | -5.7% | -12.5% |
| Op cache misses | -8.6% | -6.1% |

Medians of 7 and 5 alternating runs; single runs differed by up to 7.5% and 4.9% in cycles. The Java test's code went from 63.7 to
60.1 bytes per guest instruction. `bench_dispatch` ran 12.8% fewer instructions; its cycles varied by 51% and say nothing.

Umamusume's settled home screen, main thread, one minute each, both builds with a filled disk cache:

| Per frame | Old, minutes 1 and 2 | New, minutes 1, 2 and 3 |
|---|---:|---:|
| Cycles (million) | 49.8, 48.6 | 43.8, 43.2, 44.1 |
| Instructions (million) | 75.4, 75.6 | 71.7, 71.4, 71.3 |
| Cycles waiting for code | 30.9%, 30.2% | 29.9%, 29.7%, 29.8% |
| Frames over 50 ms | 7, 11 | 8, 11, 9 |

That is 11% to 12% less work a frame at the same 30 FPS, from one session of the old build and one of the new. A session of the new
build with an empty cache gave 44.9, 42.1 and 40.0. The share of time spent waiting for code hardly moved and slow frames did not
change, so most hot code still does not fit. Other games and other CPUs were not measured.

The first version dropped the `jit_stop_pc` test without replacing it, on the grounds that the only stop address in use can never hold
guest code; `jit_mt_publication` caught it. A null table also crashed host tests that enter a block directly.

## Jolly release: instructions that ran and gave wrong results (2026-12-21)

These bugs were bad. The guest got no error, only a wrong value or a missing effect, and except where noted
the JIT and the interpreter agreed on it. Fixed in FrostJIT 1.1.0.

| What the guest did | What it got before | Now |
|---|---|---|
| Set a rounding mode or flush-to-zero in FPCR | add, subtract, multiply, divide, fused multiply-add and integer-to-float still rounded to nearest and kept subnormals | rounds and flushes as FPCR says |
| Read `cntvct_el0` or `cntfrq_el0` | 0 | `CLOCK_MONOTONIC` in nanoseconds, and 1 GHz |
| Ran `cfinv`, `axflag` or `xaflag` | flags unchanged | flags change |
| Read NZCV with `mrs` at the top of a small loop, before the loop set it (JIT only) | the flags from before the loop | the flags of the previous pass |
| Ran `dc zva` | memory unchanged | 64 bytes cleared |
| Used a system register or operation the core does not have | reads gave 0, writes vanished | illegal instruction |
| Ran `pacia`, `pacib`, `pacda`, `pacdb`, `autia` or `autib` | ran as `rbit`, `rev16`, `rev32`, `rev`, `clz` or `cls` | illegal instruction |
| Ran `stllr` | nothing stored | stores |
| Read a mapped file that another process had shortened | the host process crashed | memory fault |
| Ran scalar `fcvtxn` on a NaN with FPCR.DN set | the operand's NaN | the default NaN |

Three habits let them live. Most checks compare the JIT with the interpreter, which share the decoder and the host's
FP mode, so both were wrong together. The decoder took every system instruction it did not know as a harmless one,
against this repository's own rule. And a known gap was parked: the fuzz run of 2026-12-18 below found 258 rounding
cases against QEMU and left them.

Rounding: MXCSR now holds the guest's RMode and FZ while guest code runs, and the host's default outside it
(`System/Core/HostFloat.hpp`). Every value both sides computed matched QEMU in both engines: 1,620,000 random FP and
SIMD encodings in nine FPCR settings (about a tenth are valid instructions) and 1,512,000 cases over 504 FP
instructions in ten. Before, a directed mode gave about 450 wrong results in 50,000 random encodings. Three
loops in the default mode (scalar min/max, a BL callee, vector add and min) ran within run-to-run noise of the old
build on a Ryzen 7 5800X3D.

Flags: `cfinv`, `axflag` and `xaflag` first went through an interpreter step (about 24 ns for `cfinv`), then became inline
code on the stored flags (`emit_flag_op`; 0.7, 1.6 and 1.8 ns per pass of a small loop). All 16 flag inputs match QEMU. The stale loop flags
turned up in that work: the scan that lets a loop skip storing its flags did not count `mrs` from NZCV as a reader.

Still open:

- FPSR's cumulative flags are not set by ordinary arithmetic. A division by zero leaves DZC clear.
- Under FZ, a result that would round up to the smallest normal number stays. Arm flushes it, because it tests for a
  tiny result before rounding and x86 tests after.
- No game has been run with these changes.

Merged into Bifrost the same day. The newer LD1/ST1 register lists (`compile_guarded_vector`) skip `emit_memory_guard`, so a
shortened file still killed the process there; they now touch both ends of the span as well, and `test_truncated_file` has
the two cases. `late_tls` wrote `tpidrro_el0`, which is undefined at EL0 (QEMU agrees), and no longer does. On the merged
build 5,600 random sequences against QEMU (4,000 with a random FPCR) and 9,600 with a random FPCR against an Armv9 phone (Exynos 2400e)
gave no mismatch; 2.2.0 before the merge fails the same test. The refused system instructions in 72 Unity and game libraries: none.
In Android's and glibc's own libraries they belong to MTE, SME, GCS, POE and RNG, which AT_HWCAP and AT_HWCAP2 do not offer.
CoreMark, `bench_dispatch` and `bench_directbl` stayed within run-to-run noise.

## Compare and test next to their reader (2026-12-21)

Bifrost `e2e1f0f5` plus this change. One Umamusume loop, 4% of the main thread's translated-code time, stored NZCV twice a pass and read
it back once: `ldr; tst x10, x22; and x10, x10, x24; str; b.eq; ...; subs; ldr; b.ne`. The AND overwrites RFLAGS, so the TST was packed
before it and the branch tested memory. The TST now runs just before the store. The pack stays, for a fault in the store or in a later
load; the reload is gone. The second pack also stays: the loop begins with loads, whose fault must show the flags.

Copies of the loop, headless build, one CPU, median of several code placements or 3 runs:

| next index | before | after |
|---|---|---|
| read from memory, as in the game | 2.14 ns | 1.88 ns |
| known without a load | 1.97 ns | 1.64 ns |

With other array sizes the gain was 1% to 5%. The Java test (15 pairs; one run took 51 billion cycles instead of 40 and didn't repeat) and
CoreMark (3 runs) showed no clear change.

Rejected: leaving NZCV in RFLAGS across an unguarded access and packing it in the fault exit. It took the loop from 36 to 27 x86 instructions
a pass, and to 1.40 ns with a known index, but to 2.79 ns with one read from memory at every code placement. With arrays that never share
their low 12 address bits it only broke even. A false dependency of the load on the store before it would explain that; it wasn't proven.

`jit_nzcv_fault` has six new cases, also run under QEMU, and 3,200 random sequences of a setter, integer ops and CSEL matched QEMU. Not
measured: Umamusume with the change.

## Lane inserts and FADDP without a helper (2026-12-21)

The same Umamusume session spent 1.0% of the main thread inside the C++ helper for INS from a general register, and more
around the calls, where every cached vector is stored and loaded again. Nearly all of it was `mov vN.s[3], wzr`, which clears
the fourth lane of a vec3. The FADDP helper took 0.3%.

INS is now `pinsrb/w/d/q`, or one `insertps` when a 32- or 64-bit lane is cleared. Vector FADDP is `haddps`/`haddpd`, with NaN results
stepped by the interpreter as in the scalar form. Both need SSE4.1; older CPUs keep the helpers. A loop of FMUL, the
instruction and FADD, two runs:

| | before | after |
|---|---|---|
| `mov v5.s[3], wzr` | 11.1 ns | 0.7 ns |
| `mov v5.s[2], w0` | 11.3 ns | 1.0 ns |
| `faddp v5.2s, v5.2s, v3.2s` | 12.0 ns | 1.7 ns |

`jit_native_simd_inline` covers every lane and size, aliases and a loop with cached registers, also under QEMU. Random sequences
with these words added showed no difference from QEMU (34 batches of 400).

Rejected: FRECPS as `vfnmadd231ps`. It took 1.2 ns instead of 29, but ignores FPCR and the FPSR exception bits, and
`jit_simd_recip` failed. That helper (FRECPS and FRECPE) took 0.55% of the thread and stays. Not measured: Umamusume with the
change, other games.

## Setting bits with an exclusive loop (2026-12-21)

Bifrost `32e45bb0` plus this change, Ryzen 7 5800X3D, Linux 7.3. In a live Umamusume session (screen not recorded) one
block held 4.9% of the main thread's translated-code time: `ldxr; orr; stxr; cbnz` on a bitmap, probably a garbage
collector's card table. The pair ran about 80 x86 instructions with two locked ones. In 1,564 samples taken just after
the store the bits were already set every time.

The loop is now one operation that returns after the read when nothing would change, in about 34 instructions, half of
them the page check. A timing loop, call and return included, one CPU, three runs:

| | before | after |
|---|---|---|
| bits already set | 7.3 to 7.6 ns | 3.9 ns |
| a new bit | 7.3 to 7.6 ns | 5.5 ns |

The Java test hardly uses the pattern and did not change: instructions +0.5%, cycles +0.1% over 4 pairs.

`jit_llsc_native` checks results, registers, the reservation, four CPUs on one word, and the fault on a read-only page.
Letting the guard take its bypass again fails that last check. QEMU passes the new checks (its ABA stack failure is older).
Not measured: Umamusume with the change, other games. The next loops in the same profile were LDAXR/SUBS/STXR
(0.5%) and LDXR/ADD/STXR (0.3%); they still run as pairs.

Taken back on 2026-12-28: a write that is left out orders nothing, so after a `DMB ST` another CPU could clear the bits and
still miss the store before the barrier (`jit_memory_order`). Writing the same value without the bucket was not enough
either, since an LDAXR/STXR loop that clears the bits did not notice it. The loop is still one operation, but it always
takes the bucket and writes. Bits already set, Ryzen 7 5800X3D, inline loop: 2.0 to 2.1 ns -> 3.6 to 3.7 ns.

## Android accesses without the bounds check (2026-12-21)

Bifrost `c54f9bb8` plus this change, headless release build on a Ryzen 7 5800X3D, Linux 7.3.
With the late tag strip a tagged address is caught by the compare; without the
compare it is non-canonical and faults. So Android's plain accesses can use the
unguarded path Linux programs had. Two things stood in the way.

Scudo tags its chunk headers. With no fallback the Java test took 125,986 faults and
the container test 1,778,839. An access that faults on a tag now gets its gate back:
64 and 8 faults.

ART opens a userfaultfd at startup, and registered missing pages were only software
flags in some cases: ranges registered with data in them, pages a huge page had filled,
pages never touched. The last were wrong with the gate too (128 of 256 pages read zero
in `c54f9bb8`). Every registered range is now armed on the host before pagemap is read.

A stress test with writers during moves then lost single writes. A thread on checked
code saw the MISSING flags before the host move ended, and its handler copied a page
another CPU was still writing through its old translation. `check_access` now takes the
memory lock before it reports the page.

CPU time, user plus kernel, against `c54f9bb8`, disk cache off, alternating pairs:

| Java test | CPU time | wall time |
|---|---|---|
| CMC collector (what apps use), 4 pairs | -34% to -36% | -28% to -31% |
| CC collector, 5 pairs | -22% to -24% | -18% to -22% |

With and without the check in one binary, user cycles only: CoreMark -6% (21 pairs,
-11% to +18%) and containers -6% (127 pairs, -28% to +53%), both noisy.

56 Java runs with CMC on an overloaded CPU gave the right result, half the loops with the
disk cache on. With userfaultfd blocked by seccomp every access keeps its gate, and both this
build and `c54f9bb8` lose a write a few times in ten thousand moves. The stress test makes
fewer moves than before (2,338 and 2,088 in 4 s against 2,727 and 2,797): unchecked accesses
find each missing page through a host fault. One Umamusume session ran over 18 minutes without
a crash; no frame times were taken. In a VM on Linux
6.18.60 the userfaultfd, page move and fault tests pass and three Java runs with CMC give the
right result. Not tested: kernels older than that, Intel hosts, other games.

## Disk cache records on its own thread (2026-12-21)

Bifrost `c4424703` plus this change, headless release build on a Ryzen 7 5800X3D.
With the disk cache on, every miss used to be compiled in recordable form by the
thread that needed it, often twice, with all compiles serialized. That code lacked
side exits, register passing, cold stubs and the late tag strip, and only hits that
ended in a forward conditional branch could earn Carry. Filling the cache cost more
than a full cache saved.

A miss now compiles as it does without the cache, on all compilers. One thread at
nice 19 (`CacheRecorder`) compiles the block again for the record. Every hit counts
its entries. Self-loops are left out, which also removed the four-byte stop-PC
relocation. The Carry hints are gone. Records are packed (format 7), and each batch
in a segment ends with an index.

Medians of user-mode cycles in billions, five rounds before and four after. The
two sets ran at different times, so compare within a row.

| Program | Before: off / filling / full | After: off / filling / full |
|---|---|---|
| Java test on ART | 59.4 / 93.8 / 58.7 | 54.7 / 57.2 / 53.4 |
| CoreMark | 4.98 / 7.66 / 5.90 | 4.84 / 4.84 / 4.82 |
| Containers | 0.76 / 0.945 / 0.659 | 0.665 / 0.702 / 0.663 |

Wall time for the Java test was 4,341 / 6,594 / 4,078 ms before and 4,016 / 4,117 /
3,738 ms after. Containers lost most of its gain: 13% fewer cycles with a full cache
before, none now. Starting and stopping ART alone (five rounds) took 934 ms with the
cache off, 1,067 ms filling and 659 ms full. "Filling" includes the recorder's own cycles
only while the program runs; what is still queued at exit is dropped.

Two mistakes on the way. The recorder asks the `ExecutionContext` for native libc
routines, and stopping it in `~FrostJIT` was too late: `~Emulator` had already
destroyed that table. One timing run crashed, and 70 more did not. A probe build
found the recorder still at work there in 40 of 40 runs, and in none after
`~Emulator` stops it first. Stopping it early then dropped the queue even when a test
asked for a drain, which `jit_disk_cache` caught as 200 misses.

Checked: 131 unit fixtures with the cache off, filling, reusing and verifying gave
the same exit codes with no mismatch. Not measured: any game or Android app.

## Address tags stripped after a failed bounds check (2026-12-21)

Bifrost `f5f9f2f6` plus this change, SDL/GL release build on a Ryzen 7 5800X3D.
Under the Android runtime every access stripped the address's top byte and then
compared it with the window bound. A matched pair of glibc CoreMark builds, one
enabling the tagged-address ABI, put strip and compare together at 13.9% of
cycles and 26.3% of instructions (five alternating pairs, ranges apart).

A tagged address is past every bound, so the compare already catches it. With
`Memory::set_late_tag_strip` the access compares the raw address. The cold tail
strips the tag in the access's own scratch, tests the gate again and jumps back,
or goes on to the page checks. The compare stays: it is also the gate that
software page checks close.

The first version did this for every guest with data TBI. Static Bionic CoreMark
enables the ABI, so its heap pointers are tagged and each access took the tail:
+26.7% cycles, +8.9% instructions. The host now picks the policy. Bifrost picks
it for the Android runtime, which refuses the ABI to apps.

Alternating pairs of one binary, `BIFROST_LAZY_TAG=0` against the default, under
`--android-runtime`. Medians in billions of user-mode cycles. The change is the
median of the pairs.

| Program | Pairs | Early strip | Late strip | Cycles | Instructions |
|---|---:|---:|---:|---:|---:|
| Java, 4 threads, allocation and GC | 4 | 59.59 (59.34–60.08) | 53.02 (52.71–54.81) | -10.9% | -11.3% |
| CoreMark `-O3`, 30,000 iterations | 6 | 7.64 (7.53–7.71) | 6.92 (6.69–7.27) | -9.4% | -6.4% |
| Object updates through pointers | 6 | 1.30 (1.26–1.37) | 1.20 (1.19–1.25) | -7.9% | -5.6% |
| malloc and free | 6 | 2.44 (2.40–2.50) | 2.33 (2.24–2.43) | -4.7% | -5.5% |
| C++ maps and strings | 6 | 0.72 (0.71–0.73) | 0.69 (0.67–0.72) | -4.3% | -5.6% |

One pair of the maps and strings runs was slower (+0.4%). The static Bionic
CoreMark keeps the early strip. Against the build before the change it retired
the same instructions; three pairs gave +3.8%, +2.0% and -0.1% cycles.

Checked with `make verify`, 139 filtered tests with the JIT and 112 with the
interpreter, the Bionic bootstrap test and `jit_lazy_tag`. A throwaway probe sent
tagged and untagged addresses through the same scalar, pair, writeback, vector
and atomic instructions and into faults. Its output matched the interpreter in six
JIT settings. A Java GC run gave the same results as a desktop JVM. That ART uses
the concurrent copying collector, so closed gates were covered by
`jit_guard_stubs` alone.

Umamusume ran with it for several minutes, and its ART logged concurrent mark
compact (userfaultfd) collections; that was not a comparison of the two orders.

Not measured: the gain in a game, an app that tags its own pointers and code size. The probe does not finish within 75 seconds
under `BIFROST_JIT_VERIFY` with either order. Disk-cache recordings keep the
early strip until a block is translated again.

## Vector helpers and deferred writes across calls (2026-12-20)

Bifrost `ba45ee4a`, SDL/GL release build on a Ryzen 7 5800X3D. The local
Subway Surfers Unity library with SHA-256 prefix `26d3bf70` has the
worker loop at `0x57bc38` and the BL to `0x57d3e4`. Other installed
versions differ. A standalone replay rebuilt the empty-queue path with
64 slots and 20,000 passes. It checked the final loop counter against
QEMU. It did not run the game or the path that dequeues work.

The first conditional exit needs X8 and X9. The followed BL stop needs
those and X0, and the callee's stack stores and acquire loads can fault.
The second LDAR also needs its old X8 address on failure. Normal promotion
removed four hot guest writes without an extra spill. Keeping the old
four-op lifetime limit removed just the address write. The final 33-instruction
translation including recovery grew from 1,496 to 1,505 bytes.
A separate fault probe kept ten arithmetic results live across LDAR.
Unrestricted extension added three spills and one reload. Checking pressure
at the last observer restored the baseline two spills and two reloads,
and the signal frame held all four expected values.

The vector probe ran three million iterations with integer arithmetic
and a comparison live across FRINTA. The helper change alone removed
one spill and reload. The helper still saves the window and invalidates
caller-saved registers. The Capstone body checker does not cover C++ calls.

Sixteen alternating runs per build on CPU 3. Medians in millions of
user-mode events for the whole process. Cycle ranges overlap.

| Probe | Instructions before → after | Cycles before | Cycles after |
|---|---:|---:|---:|
| Worker replay | 350.81 → 341.96 | 150.69 (145.91–158.39) | 145.23 (141.90–160.20) |
| Vector helper | 833.02 → 788.03 | 298.55 (290.97–310.56) | 296.23 (292.95–320.07) |

Helper timing changed direction between runs. Ten alternating cold
structure-transfer runs had median compile times of 8.015 and 8.080 ms.
Both full CoreMark runs validated at 0xcc42. Zstd round trips passed.
The register-passing, FP rounding, variable shift and generated native
SIMD fixtures matched QEMU under the interpreter and nine JIT settings.
The publication test checked stops at the callee and continuation, nested
return, changed targets and invalidation in both publication modes.

## Unsigned conversion and stored flags (2026-12-20)

A five-million-iteration loop kept three sums live across CMP, UCVTF D24,
X9, #1 and CSEL HI. On Bifrost `0c281e26` the conversion spilled a value
and CSEL reloaded it. Reserving scratch before the conversion split moved
the spill to CSEL. Testing stored CF and ZF together removed that spill
and reload from the whole loop. All builds still loaded the conversion
input. The final three integer values matched QEMU.

Eight runs per SDL/GL build on CPU 3, reversing order each round.
Whole-process user instructions fell from 362.0 million to 342.0 million
with both changes. Conversion alone stayed at 362.0 million. Median user
cycles were 220.1, 218.5 and 219.4 million respectively for baseline,
conversion alone and both. The ranges overlap. Short CoreMark runs also
overlapped. Separate 300,000-iteration runs validated with CRC 0xcc42
before and after. No gameplay or compilation latency measurement.

The checked runner rejected a missing low-bit scratch declaration and
a JNS target displaced by one byte in separate temporary builds. Eight
conversion, select and compare fixtures matched QEMU with the interpreter
and eight JIT configurations. The branch check covers this conversion's
local split and join only. Calls and recovery paths remain outside it.

## Scoped scratch registers (2026-12-20)

Four alternating runs against Bifrost `9c04c610` on the Ryzen 7 5800X3D
used the SDL and GL build. A five-million-iteration scalar FP loop with
six live integer inputs retired 12.95% fewer instructions and used 36.54%
fewer median user cycles. Its loop block went from four stack spills to
zero and five reloads to one. Hot code shrank from 741 to 685 bytes and
cold code grew from 480 to 518. With the vector cache off, retired
instructions fell 11.98%.

Forcing RAX for scratch bypassed register-passing preferences and added
0.81% instructions to the Unity worker. Restoring the allocator's choice
left a 0.004% increase. Median cycles rose 1.6% on the worker, 2.3% on
the Unity probe and 3.0% on a cold structure-transfer run. These short
runs establish no gameplay gain. Fourteen fixtures matched QEMU across
the interpreter and eight JIT configurations.

## Choosing results around fixed clobbers (2026-12-20)

Compared against Bifrost `9657fcbc` on a Ryzen 7 5800X3D with SDL and GL.
The existing width and load pre-scan now collects sparse GPR masks as
`scan_result_constraints`. A separate query for every IR op cost up to
0.40% more process instructions on Zstd decompression. Sharing the scan
and skipping the search when there are no events reduced that to 0.04%.

In the live-sum loop from `jit_mvni_softfloat`, guest `0x40017c` produced
v50 in RAX. ORR and BIC at IR positions 14 and 15 needed RAX before
the final read at 16. LEA now writes R8 directly. The intermediate
STORE_REG remains. With the cache off, ranking fresh destinations as
well as dying inputs also removed an RCX stack store and reload.
The host profiler regression checks an ADD across UMULH. The original
multiply emitted one spill, the new block has no spills or reloads.
A separate block with UMULH at IR index 80 returned 44 on both builds
and QEMU.

Allocation profiling used to disable two packed FP paths. A group now
has one range attributed to its first PC. With profiling off and on,
`jit_simd_fp_nan` emitted 135,074 bytes both ways and
`jit_simd_fp_indexed` emitted 269,493 bytes both ways. The profiles
contained nine and one grouped ranges respectively.

Six alternating runs on CPU 3. Medians in millions of user-mode events
for the whole process. Cycle ranges overlap in every row.

| Workload | Cycles before | Cycles after | Instructions before → after | Dispatched loads before → after | Dispatched stores before → after |
|---|---:|---:|---:|---:|---:|
| Live sum, 20M iterations | 315 (305–323) | 314 (305–364) | 807.67 → 787.67 | 114.74 → 114.96 | 118.23 → 118.29 |
| Same, vector cache off | 310 (306–338) | 308 (302–326) | 1047.40 → 987.40 | 215.07 → 195.20 | 218.28 → 198.30 |
| CoreMark, 5,000 iterations | 1133 (1124–1161) | 1136 (1120–1163) | 3546.57 → 3546.58 | 965.65 → 965.54 | 562.30 → 562.09 |
| Mixed simulation, 1,000 frames | 534 (528–541) | 532 (528–534) | 1584.42 → 1584.44 | 320.52 → 320.69 | 215.45 → 215.39 |
| Unity transform | 628 (615–639) | 632 (616–654) | 2893.50 → 2893.61 | 715.58 → 715.16 | 102.59 → 102.63 |
| Unity worker | 326 (321–355) | 328 (323–336) | 1182.63 → 1182.79 | 363.06 → 363.13 | 246.04 → 246.09 |
| Zstd -3, baseline executable | 484 (478–566) | 484 (479–503) | 1053.28 → 1053.45 | 366.68 → 366.80 | 217.48 → 217.67 |
| Zstd decompress | 249 (246–250) | 250 (248–253) | 508.30 → 508.51 | 167.42 → 167.55 | 83.15 → 83.20 |
| Cold structure fixture | 131 (130–137) | 131 (129–134) | 231.21 → 231.28 | 91.04 → 91.06 | 27.56 → 27.65 |

Eight cold structure runs had median compile times of 8.09 and 8.095 ms.
Emitted code fell from 707,604 to 703,443 bytes. Both 300,000-iteration
CoreMark runs validated with CRC 0xcc42. Zstd restored the original bytes
and the simulation hash was 3efffcac83273436. Unity's transform matched
on 4,080 bytes, the worker only reported completion. No gameplay capture.

Thirteen focused fixtures matched QEMU and the interpreter across JIT
variants. Separately, QEMU reported a zero fault address for the high
address in `jit_guard_stubs` and lacked userfaultfd. The baseline, JIT,
interpreter and software-guard run each passed all 25,530 fixture checks.

## Instruction effects for integer FP and vector transfers (2026-12-20)

Baseline Bifrost `c78e5189`, SDL/GL release builds, Ryzen 7 5800X3D.
Joined sampled user instruction pointers to emitted IR ranges with a GPR
spill. These rank candidates within a workload. Sampling can skid, and a
range contains the whole operation, so the counts aren't spill counts.

- In CoreMark the CSEL ranges led with 88 samples, then LOAD_REG (29)
  and UBFM (27). At `0x4013f0` a CSET spilled RAX, restored all flags and
  reloaded RAX later. XOR, TEST of the stored Z bit and SETE now use
  the allocated result. The Unity transform also sampled a CSEL range
  (56 samples), but the new one-bit path didn't materially change its work.
- In the mixed simulation FP_I2F_FIXED led (318), then FP_I2F (101),
  FP_F2I (31) and SIMD_ST16 (24). At `0x400d68`, UCVTF S24,S24 spilled
  RAX and RCX, copied 64 bits from XMM7, cleared the high half and
  converted. MOVD into EDX and CVTSI2SS now leave both other values in
  place. The two stores and two reloads disappeared from the hot path.
  The fault tails still publish the values at their own instruction.
- In Zstd compression SHR led (111), then NEG (13) and CLZ (12).
  At `0x41a8cc` the two SHRX operands went to stack and back to pack
  NZCV. Preserving flags through SHRX alone left a spill and reload on
  the next UBFM. Packing there with mapped GPRs preserved removed the
  remaining pair. The CL fallback still packs before the shift.
- The Unity worker had no sampled range matching that filter. Guarded Q,
  list and lane transfers gained write checks. Their access order, guard,
  fault registration and recovery code are unchanged.

The Capstone runner checks byte, dword and full-width GPR destinations.
Omitting CSET's result in a temporary build failed at `0x401b38` on
`sete dl`. The checker excludes branchy U64 conversion and allocator setup.
It cannot prove reads, memory ordering or fault state. Eight guest fixtures
matched QEMU and the interpreter across normal JIT, cache overrides,
forced CL, software guards, Lean, immediate Carry and register passing off.
A separate conversion matrix covered signed and unsigned W/X and S/D
inputs, aliases, dirty upper bits and scales 0, 1, width minus one and
width. All engines produced 7a88005d78762300. QEMU's Haswell model passed
the CSET, shift and scalar conversion fixtures. The host glibc required
x86-64-v3 and would not start with BMI2 masked.

Six alternating runs on CPU 3. User-mode process totals in millions,
including startup. Median cycles with observed ranges in parentheses.
The host was shared, and some runs overlapped validation. Every cycle
range overlapped. The instruction reductions don't establish a speedup.

| Workload | Cycles before | Cycles after | Instructions before → after | Dispatched loads before → after | Dispatched stores before → after |
|---|---:|---:|---:|---:|---:|
| CoreMark, 5,000 iterations | 1143 (1113–1473) | 1159 (1123–1585) | 3547.41 → 3546.53 | 968.31 → 964.66 | 563.84 → 561.48 |
| Mixed simulation, 1,000 frames | 700 (603–775) | 666 (556–710) | 1598.16 → 1584.79 | 311.85 → 308.24 | 214.41 → 210.15 |
| Unity transform | 682 (662–741) | 719 (636–825) | 2893.40 → 2893.50 | 713.57 → 713.13 | 102.22 → 102.01 |
| Unity worker | 351 (342–376) | 342 (337–351) | 1182.63 → 1182.80 | 362.29 → 362.41 | 245.93 → 245.95 |
| Zstd -3, baseline executable | 508 (494–520) | 502 (485–552) | 1063.05 → 1050.94 | 370.26 → 364.51 | 222.64 → 216.22 |
| Zstd decompress | 251 (246–294) | 252 (245–275) | 510.15 → 506.94 | 168.54 → 166.74 | 84.65 → 82.69 |
| Cold structure fixture | 131 (125–141) | 128 (126–133) | 231.11 → 231.23 | 90.82 → 90.92 | 27.56 → 27.58 |

The simulation hash was 3efffcac83273436. Zstd produced identical bytes
and restored the input. The Unity transform matched over 4,080 bytes.
The worker reported completion only. No gameplay capture. Eight verbose
structure runs gave median compile times of 8.09 and 8.24 ms with 707,649
and 707,604 bytes emitted. Both stayed within the same cache allocation.

Both full CoreMark runs validated at 250,000 iterations (CRC 0x5275).
The candidate took 50.79B cycles versus 48.17B before. Eight more
30,000-iteration runs per build gave medians of 6.08B versus 5.91B
and ranges of 5.93–6.33B versus 5.75–6.94B.
A temporary build of each revision inserted 0 to 77 bytes of INT3
padding in steps of seven before each block. At 20,000 iterations the
candidate used fewer cycles at seven of twelve placements. Paired cycle
changes ranged from −2.53% to +3.99% with median −0.49%. Instructions
fell about 0.03% throughout. Short runs checked CRCs only and were below
CoreMark's ten-second floor. No padding is in the release build.

## Forced spills at vector immediates and terminal tests (2026-12-20)

Compared with Bifrost `0fc3f91b` on a Ryzen 7 5800X3D, GCC release build
with SDL and GL. A temporary probe logged the dirty occupant, free register
and next use. The allocation profile and x86 dump placed both accesses
inside the repeated body. The timing builds had no probe. The two changes
were also built separately and run in alternating order.

- In a loop like `jit_mvni_softfloat`'s live sum, ORR at guest `0x400180`
  spilled RAX to `[rbp-0x90]`. BIC borrowed RAX again, then ADD reloaded
  both identical inputs with one load. One move to free R8 replaced both
  stack operations. With live comparison flags the first attempt added a
  push/pop around LAHF later in the loop. Keep that case on the old path.
- At CoreMark's `0x4011ec`, TEST consumed RAX before a store to
  `[rbp-0x10]` that neither successor read. Earlier exits restore snapshots.
  Rejecting every block with deferred writes brought back spills at
  `0x402b84` and `0x402bf4`. Each deferred write has a replacement before
  the terminal branch, so that restriction was removed.
- `clobber_host_reg` can run before the current read. `flush_dirty_host_regs`
  calls `evict_vreg`, which preserves dirty values or skips the store for
  rematerializable constants. `flush_scratch_host_regs` alone leaves mappings
  intact. None can infer death from a missing *later* use. Structure guards
  already flush RAX/RCX/RDX before the body and still need the address.
  Helpers, guards and generic flushes keep their existing behavior.

Six alternating runs per build on CPU 3. Medians below are user-mode
process totals in millions, including startup. Parentheses give cycle
ranges. The host was shared and every cycle range overlapped.

| Workload | Cycles before | Cycles after | Instructions before → after | Dispatched loads before → after | Dispatched stores before → after |
|---|---:|---:|---:|---:|---:|
| SIMD sum, 20M iterations | 302 (300–412) | 302 (299–409) | 827.67 → 807.68 | 135.20 → 115.11 | 138.30 → 118.28 |
| Pinned counter, 20M iterations | 167 (164–296) | 166 (163–183) | 487.31 → 467.31 | 134.79 → 134.89 | 58.18 → 38.19 |
| CoreMark, 5,000 iterations | 1105 (1099–1125) | 1112 (1105–1130) | 3547.63 → 3547.40 | 967.75 → 968.79 | 563.34 → 564.12 |
| Mixed simulation, 1,000 frames | 547 (544–736) | 556 (545–739) | 1597.75 → 1597.68 | 324.14 → 324.26 | 219.88 → 219.79 |
| Unity transform | 633 (617–731) | 637 (630–708) | 2893.29 → 2893.23 | 715.52 → 715.20 | 102.51 → 102.46 |
| Unity worker | 333 (328–354) | 332 (329–332) | 1182.64 → 1182.57 | 362.99 → 363.12 | 246.04 → 246.08 |
| Zstd -3, baseline executable | 507 (492–522) | 499 (492–535) | 1061.23 → 1061.33 | 370.00 → 370.61 | 222.66 → 222.95 |
| Zstd decompress | 253 (248–304) | 254 (249–265) | 509.87 → 510.01 | 168.69 → 168.75 | 84.65 → 84.66 |
| Cold structure fixture | 164 (130–185) | 152 (129–185) | 231.03 → 231.13 | 86.67 → 88.75 | 26.77 → 27.15 |

Both 250,000-iteration CoreMark runs validated with CRC 0x5275. Zstd
round trips matched byte for byte. The simulation hash was 3efffcac83273436.
The transform matched on 4,080 output bytes. The worker reported completion
only. No matched gameplay capture or frame-time claim.

A temporary pressure sweep kept 3–16 values live with the vector cache off.
It exercised two clobbers and a full register file. Across translated blocks
spills/reloads/evictions went from 161/130/160 to 154/123/153. Zstd on a
128 KiB sample kept 22 rematerializations and 21 avoided constant stores.
These counts describe emission. QEMU, the interpreter and the JIT agreed
on the pressure sweep, both focused fixtures and smaller application runs.
Ten verbose `jit_neon_struct no-fault` runs gave median compile times of
8.80 and 8.24 ms (7.92–16.46 and 8.03–16.67). Both emitted 707,649 bytes
with no cache growth or overflow.

## Tag-strip count in a register and covered-address reuse (2026-12-20)

Android r30 CoreMark's inlined list reversal (`core_bench_list`, loop block
`0x23f33c`, five ARM instructions) ran 15 x86 instructions per pass: two moves,
`mov eax,0x38; bzhi` before the load, the bound `cmp; jae`, the load, the same
`mov eax,0x38; bzhi` again before the store (the store was already covered, so
it had no compare), the store, `test; jne` and the three-instruction epoch poll.
Clang's native x86 loop is six instructions. Two changes take it to 12:

- A pinned loop that untags with BZHI keeps the count (56) in the next free
  callee-saved pin register (`tag_count_reg_`, `select_arch_pins`), loaded
  once before the body. It is reserved only next to an arch pin and while the
  pin picker's temporary estimate still fits the smaller pool.
- A covered access takes its cover's untagged scratch when the cover is the
  last deferred guard and no byte was emitted since it ended
  (`DeferredGuard::end`, `disp`).

On a Ryzen 7 5800X3D, CPU 3, 200,000 iterations, 12 int3-padding placements
against a headless build of `700f44ae`: retired user instructions fell 2.10%
at every placement (194.64G to 190.56G). Cycles moved by a median of +0.06%
and were faster at 4 of 12; a game was running on the machine during the runs,
and two runs were outliers (the first baseline +17%, one changed run +28%), so
the cycle result is undecided rather than neutral. All 24 runs validated
(`crcfinal 0x4983`). The repeated strip sits off the pointer-chase chain, so
no cycle gain was expected on this host; the 2026-12-18 tag-reuse attempt
(-1.8% instructions) measured the same.

`jit_guard_stubs` gained tagged covered pairs (including a covered store to a
read-only page) and a pinned list reversal over pointers with a different tag
each, with a fault on the covered store mid-loop; with the gate closed every
access goes through the cold page-check stub and back. Breaking the reuse
(displacement + 8) crashes the fixture. Breaking the count (60) passes: the
partly tagged address fails the bound check and the interpreter completes the
access, so a wrong count shows only as slowness. `make verify`, the
`jit|prctl|guard` set (76 tests), `test_android_bionic.sh` and
`test_android_native_libc.sh` passed. Not run: the core's own `make check`
(include check), Idunn's `make frostlib` build, Android apps or games,
and cycle measurements on a quiet machine or on hosts with lower IPC.

## Shared effects for straight-line SIMD (2026-12-19)

The first four declarations cover vector logic, MOVI/MVNI, immediate ORR/BIC
and multiple structures. In separate test builds, omitting RAX, XMM0 or the
flag clobber made the Capstone checker reject MOVABS, VMOVQ and integer OR,
respectively. The cached and uncached immediate tests also matched QEMU.

Six alternating pairs against the previous build (`48ec0e07`) on a Ryzen 7
5800X3D ran a 20-million-iteration loop with a comparison, ORR, BIC, EOR
and conditional select. Median retired instructions fell from 788M to 728M
and median user cycles from 219M to 209M. With the vector cache disabled
the figures were 1,128M to 1,088M instructions and 478M to 474M cycles.
The Unity transform replay and mixed simulation showed no clear timing gain.
Four pairs on `jit_cache_pressure single` (4,000 generated functions) used
0.25% more instructions and 0.65% more median cycles, with overlapping
cycle ranges. This includes translation and execution.

## Register use across vector operations and branches (2026-12-19)

Compared with the LD1 build (`0d279997`) on a Ryzen 7 5800X3D. Six rounds
rotated the baseline, one change and all five changes. Figures are changes
in the median process user counters. Each row compares with its own baseline.

| Workload | Change tested alone | Instructions | Stores dispatched | Cycles | Cycles with all five |
|---|---|---:|---:|---:|---:|
| Unity transform replay `0xa8a710` | Preserve GPRs when packing NZCV before FMA | -1.6% | -18.8% | -2.4% | -1.8% |
| Tagged ST1 loop | Check four Q registers together | -27.4% | -39.5% | -28.9% | -29.4% |
| Tagged ST4 loop | Narrow the scratch mask | 0.0% | 0.0% | +0.2% | +0.1% |
| ST4 with more live integers | Same mask | -6.5% | -17.7% | -6.7% | -6.2% |
| CoreMark, 10,000 iterations | Release dying RAX branch input | -0.2% | -1.1% | -0.4% | -0.8% |
| Unity worker replay `0x57bc38` | Test LDAR alignment in place | -0.8% | 0.0% | -0.6% | -0.6% |

The store loops ran ten million iterations each and matched QEMU. The
two CoreMark blocks at `0x402b6c` and `0x402bdc` lost their stack store
between TEST and JNE. The worker replay replaced two copy-and-mask
sequences with byte tests. Cycle ranges overlapped for both workloads.
The short CoreMark runs measure counters only. A separate 300,000-iteration
run validated. Neither Unity replay measures frame times.

## Keep registers live across LD1 lists (2026-12-19)

The Unity loop at `0xa8a710` contains six two-register LD1s and one four-register
LD1. The software guard used fixed scratch registers, then the load emitter
invalidated all caller-saved mappings and rebuilt the address. Reusing the
checked address with allocator-selected scratch removed all seven sets of
three pushes and pops. In an instruction trace of the replay, frame stores
and loads per iteration fell from 14 and 24 to 3 and 3. GPR copies rose from
31 to 35. XMM copies stayed at 20.

Eight alternating pairs of tagged replays on a Ryzen 7 5800X3D compared the
previous build to this change. Median user cycles fell from 860M to 642M,
instructions from 4.02B to 2.94B, dispatched loads from 904M to 738M and
stores from 375M to 126M. Each run repeated the loop 30,000 times after
200 warmups. A separate short replay matched all 4,096 output bytes under
QEMU with tagged and plain addressing. These are isolated loop measurements.

## Keep vector lanes, intermediate writes and flags in registers (2026-12-19)

In a Subway Surfers capture, the Unity block at library offset `0xa8a710`
accounted for 0.67% of sampled user cycles. The two adjacent LD1 instructions at
`0xa8a788` and `0xa8a78c` loaded opposite D lanes. The translator treated Q=0
like the invalid .1D arrangement of a multiple-structure operation. In a
single-lane LD1 or ST1, Q selects the lane. The old helper got the right result
but ended the block after publishing eleven vectors. The replay now emits two
PINSRQs. The low-lane page-edge tests check both loads and stores.

In a separate C crowd simulation the steering loop used a scalar MOV to read
the second float of a vector. With the vector cache on it now uses VINSERTPS
instead of storing the vector and rereading a lane through CPU state.
`jit_scalar_dup` checks all widths including self-copies.

Carry now considers straight-line overwrites across memory accesses even
without a side branch, and can look through a CSEL with a temporary result.
The `replace_after_select` test moved the old x3 store from the main path
into the load's fault tail. In Zstd at guest PC `0x41d2f4`, the two selects
after a store and a pair load no longer reload NZCV. Both still have a saved
copy at the fault sites. HI/LS selects after a direct carry producer use CMC
around the select. The existing flags loader needs only RAX.

Compared the Bifrost checkout at `ec768afd` with the same release build after
all four changes on a Ryzen 7 5800X3D. Each entry is the percentage change in
the median of three process-wide user-mode perf counts, pinned to one logical
CPU and reversing the order on the second pair. Other validation was running.
Loads and stores count dispatches using the separate Zen 3 LS_DISPATCH masks,
excluding the combined load/store mask. They include guest work and host
overhead. The smaller cycle differences overlap run-to-run variation.

| Workload | Cycles | Instructions | Load dispatches | Store dispatches |
|---|---:|---:|---:|---:|
| Unity block replay, 30,000 batches of 256 iterations | −66.3% | −58.1% | −65.6% | −75.9% |
| C crowd simulation, 1,536 actors over 12,000 frames | −24.7% | −3.7% | −11.5% | −15.6% |
| Zstd level 3, single-thread compression of about 50 MiB of repeated source text | −2.9% | −2.9% | −2.9% | −7.2% |
| CoreMark, 20,000 iterations | −1.1% | −0.4% | +0.2% | −3.1% |

The Unity replay used synthetic inputs, tagged addresses and the multithreaded
JIT layout. The 255 vectors written before its exit matched QEMU byte for byte.
It does not measure game FPS or frame times. The crowd checksum, Zstd archive
and CoreMark CRCs matched the baseline. The short CoreMark runs are counter
comparisons only. A separate 300,000-iteration run validated. The temporary
replay and simulation were not added to the tree.

## Pass clean registers into pinned loops (2026-12-18)

CoreMark's matrix loops at `0x401de0` and `0x401f84` already kept their pins across
repeats. On the way into each loop, the predecessor stored values that the loop
reloaded. The new entry accepts a complete match for the subset of pins that can
cross a chain slot. Other pins still load after it. The ordinary entry, stop check,
repeat poll and fault writeback remain available. No dirty value crosses a slot.

A temporary QEMU x86-64 plugin counted executed loads from the saved GPR slots
in generated code. Subtracting 800 iterations from 1,200 gave about 49,518 loads
per iteration before and 45,477 with the prototype. This includes loads moved
to predecessor fix-ups. All five CRCs matched the native-host emulator runs.

The final build ran `Tests/Unit/coremark.elf 0 0 0 260000` on CPU 3 of a Ryzen 7
5800X3D. Against the relinked 93fa9390 control, throughput changed by +3.96%
and −2.84% in opposite run orders. Repeating against the saved checkout binary
gave +4.87% and +0.98%. All four pairs validated and matched CRCs. The final
build retired 0.42% fewer user instructions in each pair and recorded about
15% fewer user-mode store-to-load forwarding hits. Six shorter alternating pairs at 35,000
iterations all favored the change (median +4.16%, too short for scores).
Timing varied on the active desktop. Store forwarding hits do not measure
stall cycles. No Zen 2 or gameplay timings were taken.

The new `enter_pins` case passed QEMU AArch64 and the JIT. Corrupting the first
incoming pin only on the matched entry broke the case. The register passing,
MT publication and Zstd suites passed. `make verify` passed 120 differential
fixtures, 19 threaded oracles and one active-optimization oracle.

## Loop vector writeback and FP-register FCVTZS (2026-12-18)

A loop variant of the sequence fuzzer found two JIT-only bugs on 3c452cd8. Both are older
than that day's commits. It wraps two or three random words in a `cbnz`, `bne` or `cbz` plus
`b` loop counted by x27, 1 to 3,000 trips, alone or beside a parked second thread.

In a cache-active self-loop, `sshr d10, d8, #3; ssra v7.4s, v6.4s, #27` over five trips
left v7 with two trips' sums. The 64-bit shift has no SSE form, so the emitter calls
`emit_call_interp`. That stored only the vectors dirty at that point, then reloaded every
pin. V7 is written after the call, so each trip after the first lost its pending value.
NO_SELFLOOP, NO_VEC_CACHE or NO_FMA3 hid it. The call now uses
`vec_cache_writeback_all_pinned`, as the BL path did. On the replay block the only new code
is two `movups` stores before the call.

`fcvtzs s30, s5, #25; movk x30, #0xfc07, lsl #48` left the old link register in x30's low
bits. Forwarding took the FP-register form of `FP_F2I_FIXED` as a write to X30. The `movk`
read skipped the earlier store, and DSE removed that store. NO_DSE, NO_FWD or NO_OPT hid it.
The forwarding case and `writes_arch_gpr_directly` now skip the `fp_reg` form. This also
covers plain `fcvtzs sN, sM`, which is translated with zero fraction bits.

The stock fuzzer ran 8,000 cases with no mismatch. The loop fuzzer found two JIT mismatches
in 8,000 single-thread cases and three in 8,000 two-thread cases. A Galaxy S24 FE (SM-S721U,
Android 17, ARMv9.2 features including SVE2) ran the same 24,000 cases, with cumulative FPSR
exception bits masked. QEMU and the interpreter matched it on all of them. The JIT missed
only those five. The phone also passed both new checks.

An FP-focused run with random FPCR (4,000 of a planned 8,000 cases) had one JIT-only and
three split cases, all from the first bug. The other 258 had JIT and interpreter agreeing
against QEMU, all under non-default RMode or FZ, which scalar FMA, multiply, divide and
integer-to-float paths don't model. That gap was left as is by decision.

After the fix the nine replays match the interpreter in every register. QEMU still differs
on FPSR exception bits or the unmodeled rounding modes. The new `jit_neon` and
`jit_int_fp_conv` checks failed before the fix and pass after under both engines, QEMU
and the phone. `make verify` passed. 87 filtered JIT, NEON and alias suite entries passed.
`jit_mt_publication`, `jit_profiler` and `jit_emitter_slow_paths` timed out in the full
filtered run and passed when rerun alone. The loop fuzzer's original seeds then ran
16,000 single-thread and two-thread cases with no mismatch.

Not tested: memory-heavy or branch-heavy loop bodies, faulting accesses, threads touching
the same data, hosts without BMI2 or with AVX-512, and games. Speed was not measured.

## Shared code aliases and host protection failures (2026-12-18)

On 3750fff6 a guest warmed a function returning 1, changed the instruction through a
shared writable mapping and issued DC CVAU and IC IVAU on that address. The executable
view contained the instruction returning 2. The interpreter and a flush on the
executable address returned 2, but the JIT returned 1. QEMU user mode also returned 1
on the writable-only flush. Following that flush to executable aliases is Bifrost's
conservative cache policy. This probe doesn't establish an Arm architectural guarantee.

The previous standalone fix used a mapping snapshot. Both paths now query
`Memory::executable_aliases` by device, inode and file offset. The source and destination
can be mapped at different offsets. Recheck the live page after partial replacement.
A separate probe using a worker and a nonzero offset failed on round two before the
fix. The worker now observes all 100 rewrites with shared and per-thread JITs.
`test_shared_alias` covers publication by cache maintenance and by mprotect, including
turning a cached negative lookup into an executable mapping.

A memfd sealed with F_SEAL_FUTURE_WRITE before a read-only shared mapping rejected
a write upgrade on native Linux and under QEMU (EACCES). The emulator returned success
with both engines. All callers now check host mprotect and preserve its error while
attempting to restore prior permissions. The pkey syscall takes the same path. Keys
remain stubbed. Recovery if the host also refuses the rollback was not tested.

Compared the checkout executable from 3750fff6 with the SDL/GL release build on a
Ryzen 7 5800X3D, default powersave governor, active desktop. CPU 3 for the guest
microbenchmarks and CoreMark. A temporary static AArch64 fixture ran seven rounds
alternating order. Median guest times in ns per operation, second pass of each run.

| Operation | Before | Fixed |
|---|---:|---:|
| DC CVAU and IC IVAU with barriers, anonymous | 142 | 157 |
| Same, executable view | 292 | 326 |
| Same, writable view | 141 | 449 |
| One-page mprotect alternating R and RW | 2,201 | 2,347 |
| Patch RW, clean RW, flush RX and call, checked result | 2,867 | 3,038 |

The writable-only comparison includes work the old binary missed. The first fix
without a negative page hint took 384 ns on the executable view. The hint reduces
repeat lookups for pages with no executable sibling. Each pass ran 100,000 flush
pairs per view, 40,000 protection changes and 2,000 checked rewrites.

Five alternating Android 15 framework probe pairs reached FRAMEWORK_OK. Median time
was 1.331 s before and 1.332 s after. Three alternating pairs of CoreMark at 260,000
iterations validated with final CRC 0x25b5. Median iterations/s fell from 16,521
(15,562–17,029) to 15,585 (15,017–16,479). The ranges overlap.
Three shorter perf-stat pairs on the same CPU (60,000 iterations, CRC 0xbd59,
too short for a CoreMark score) retired 40.301 billion user instructions on
both builds. Median user cycles went from 11.909 to 11.775 billion. These
measurements do not establish a sustained throughput change or game frame times.

The 15 focused fixtures passed under both engines. The shared alias fixture
and cross-thread probe passed with software guards, per-thread JITs and the
alternate chain layout. The standalone tests passed in graphics and headless
builds. No game was launched.

## Standalone vCPUs and host mappings (2026-12-18)

Siblings share one Memory and JIT. The first sibling retires patched code with
`enter_multithreaded` before its handle escapes. A shared lock spans a host run,
step or budget. Creation and mapping changes take the exclusive lock without
waiting. Each CPU discards its exclusive reservation on entry after a host write
or mapping change. Fresh mappings reject overlap, including inaccessible pages.

The first alias test returned 1 after the host had changed a MOV immediate to 2.
Only the writable guest address was invalidated. The library now translates the
changed range to file offsets and invalidates overlapping executable aliases
using the mapping snapshot's file identity. A separate memfd probe with
`F_SEAL_FUTURE_WRITE` found `protect` reporting success and returning a write pointer
while the host mapping stayed read-only. The standalone path now requires host
permission changes to succeed and restores the old runs on failure. The same
probe now returns false and a null pointer.

Both chain layouts passed `test-frost-cpu` in graphics and headless builds.
`make verify` passed 120 differential fixtures, 19 threaded oracles and one
active-optimization oracle. Six focused memory, futex and alarm fixtures passed
with JIT and interpreter. A temporary C11 host ran four vCPUs on separate stacks
after closing the memfd and freeing the creator. Each sorted 32,768 elements
using freestanding AArch64 musl qsort. All five batches matched native results
in both chain layouts and with software guards. A separate four-worker LL/SC
test reached 200,010 including ten warmup increments. A stop and busy-state
probe passed 32 iterations. These tests did not cover arbitrary host pointers,
live remapping, or multi-process guest execution.

## Standalone guest traps and thread registers (2026-12-18)

A standalone SVC at PC zero spun in the JIT and returned at PC 4 in the interpreter.
`emit_call_native_svc` wrote zero to `jit_svc_pc`, which `run_block` reads as no pending
syscall. The standalone bridge now selects a block-ending interpreter step for SVC.
It captures the executed word's immediate for SVC, HLT and BRK. No Linux syscall number
or thunk is reserved. The disabled forced-dump PC moved off zero too. The standalone
archive omits Bifrost's crash reporter, wait profiler and syscall names. BRK #1000
previously printed a process crash and now returns quietly. The execution thread alone
writes `running` when it consumes an atomic stop request.

Both public state structs grew by two thread registers. Rebuild clients against the
matching headers. Checked trap encodings with LLVM MC. A temporary C11 caller linked
only the archive and ran raw AArch64 text from musl qsort with custom SVC and HLT
exits. Five 32,768-element inputs matched native qsort in both JIT chain layouts,
with software guards and in the budgeted interpreter. No guest system was booted.
The headless and graphics builds passed `test-frost-cpu`. `make verify` passed 120
differential fixtures, 19 threaded oracles and one active-optimization oracle.

## Single-threaded loops poll the preemption epoch (2026-12-18)

`frost::CPU::stop()` called from another thread never ended `run()` while the
guest looped, and Bifrost never delivered an outside signal (`alarm`, Ctrl-C,
SIGTERM) to a single-threaded guest spinning in a JIT loop: `queue_host_signal`
only queues, and `Emulator::run` drains after `run_block` returns. Single-thread
(ST) code had no poll on its cycles: a patched chain-skip slot is a direct `jmp`
with no budget, the self-loop slot was a bare `jmp`, and only ST indirect-branch
probes spent the 256-edge budget. `test_alarm_spin` hung under the JIT on both
`245a62e0` and the library-split tree and passed with `--no-jit`, so the hang
predates the split. A probe linked only against `libfrostjit.a` found `stop()`
to be the only failing case among BRK, HLT, UDF, faults, SVC resume, thunk SVC,
self-modifying code and two CPUs on two threads.

What changed:

- ST backward chain slots (both layouts) and self-loop back edges compare the
  CPU's lease with `g_jit_preempt_epoch`, as MT code does (`emit_st_slot_poll`,
  R11, in front of the slot; the original layout takes a `ret` of its own).
  Forward edges carry no poll; ST probes keep the budget.
- The ST self-loop slot is the poll's `je rel32`; differential replay zeroes the
  rel32. The jcc retarget past the old `jmp` slot (`note_selfloop_jcc`,
  `BlockEntry::selfloop_jcc_back`, `NativeBody::selfloop_jcc_back`) could no
  longer apply and is gone: cache format 6, `NativeBody` 72 bytes (asserted).
- A poll with RAX scratch loads the epoch with one `mov eax,[moffs64]` (MT
  self-loops and side exits use it too).
- `jit_request_preemption()` (async-signal-safe) advances the epoch and counts
  the request in `g_jit_preempt_requests`. `queue_host_signal` calls it after a
  successful push, `frost::CPU::stop()` after publishing its stop request. `run_block`
  returns before running code while the CPU has a request it has not taken
  (`jit_take_request`). A first version compared the epoch before and after the
  lease instead, but retirement advances the epoch in ST too, and
  `jit_mt_publication`'s ST checks, which expect one `run_block` to run code,
  failed. `jit_call_helper` takes a request before re-entering a callee and sets
  `jit_dispatch_requested`; without it, `alarm_spin`'s spin in a called function
  hung under `BIFROST_NO_CHAIN_SKIP=1`. The SDL callback loop clears that flag on
  every pass, because it can run above live generated frames, where `run_block`
  never clears it.
- `enter_multithreaded` leaves ST self-loop slots patched, so the ticker now
  bounds those loops in MT as well; before, they ran unbounded there.

Measured on the Ryzen 7 5800X3D, pinned to CPU 6, five alternating runs (a
browser loaded the machine during the final runs):

- CoreMark (`coremark.elf 0 0 0 200000`) user instructions: 119.9G before,
  141.5G with the first version, 137.6G with the one-instruction load, 133.8G
  with the `je` slot (+11.6%). A run takes about 3.9G self-loop repeats and 1.1G
  backward chain edges. Final cost at 400000 iterations (pinned CPU 3,
  performance governor, six rounds in rotating order, all validated): median
  23,261 to 22,360 iterations/s (-3.9%) and 73.30G to 76.14G user cycles (+3.9%;
  the cycle ranges, 73.09-74.83G and 76.01-76.93G, do not overlap). Earlier
  wall-time runs at 200000 iterations gave +3% to +5% with a browser loading
  the machine.
- The MT inverted layout tried for ST self-loops (the inverse condition jumps to
  the fall-through, a repeat falls into the poll and its `je` is the only taken
  jump) was slower: 79.61G cycles median (79.38-81.06G), 21,361 iterations/s,
  with 0.13G fewer instructions than the normal layout. ST keeps the normal
  layout; why the inverted one is slower was not traced.
- Syscall loop (5M `getppid`): 335 to 350 ms (+4.5%, ranges apart); 13 more
  instructions and 11 more cycles per call, from two request checks per syscall
  round trip and one chain-slot poll.
- `bench_mips`, `bench_sort`, `bench_matrix`, `bench_dispatch` and
  `bench_directbl`: within run-to-run noise.
- The Phase 4 recheck of the split itself (`245a62e0` against the split tree
  before this change): `bench_dispatch` 1,510 vs 1,397 ms (one 1,920 ms outlier
  on `245a62e0`; minimums 1,401 and 1,381), `bench_directbl`, `bench_mips`,
  `bench_sort` and `bench_matrix` equal, CoreMark +0.4%, but the syscall loop
  went from 337 to 350 ms (+3.9%) and `bench_fib --no-jit` from 7,027 to
  7,501 ms (+6.7%), both with ranges apart. Those two come from the split and are
  not addressed here.

Checked: `make verify` (120 differential fixtures, 19 threaded oracle runs, 1
active-optimization run, `frost_cpu_api` in both chain layouts);
`run_tests.sh --strict --filter 'jit|carry|native_libc|side_exit|selfloop|fork_jit|mt_|alarm|sigint|signal|window_bounds'`
84/84; the signal tests with `--no-jit` 7/7; with `--no-chain-skip` 79/81, where
`jit_cache` and `jit_disk_cache` fail the same way on `245a62e0` (both assume the
chain-skip layout). Not covered: a signal while a guest callback runs above live
generated frames (the flag clear there has no test), `GuestDebugger` interrupts
(they still do not advance the epoch), a full headless build, and any game.

## Standalone FrostJIT CPU library: Phase 1 complete and Phase 2 (2026-12-17)

Phase 1 is complete: the CPU core, reference interpreter and FrostJIT no longer
need Bifrost's Linux process or OS layer. `Source/System/Core/CPU.hpp` now
includes neither `Memory.hpp` nor `GuestDebugger.hpp` (it forward-declares
`GuestDebugControl`). The interpreter entry points are free functions in
`Source/Interpreter/Core/Interpreter.hpp` (`interp_execute`,
`interp_execute_fp`, `interp_execute_branch` and the SIMD groups) and take an
`ExecutionContext&`. `ExecutionContext` gained `raise_signal` returning whether
a handler was entered, `brk_verbose()`, `halt()` and `invalidate_code()`; Bifrost's
`Emulator` implements them unchanged. `Emulator::step` calls `interp_execute`.
No JIT emitter, IR pass, register allocator, codegen or dispatch logic changed.
`Runtime/EmulatorBridge.cpp` was split into context-only bridge functions
(`Runtime/FrostRuntime.cpp`), `jit_call_helper` (`Runtime/CallHelper.cpp`) and
the BIFROST_PROF sampler (`Runtime/RuntimeSampler.cpp`); only Emulator-specific
methods stay in `EmulatorBridge.cpp`.

Phase 2 adds `Include/FrostJIT/FrostCPU.hpp` (`frost::CPU`) and the C API
`Include/FrostJIT/frost_cpu.h`. `Source/FrostCPU/FrostCPU.cpp` implements
`ExecutionContext` with its own `Memory` and FrostJIT instance and returns
OS-independent `ExitReason` values (`Stopped`, `BudgetExpired`,
`SupervisorCall`, `Breakpoint`, `MemoryFault`, `IllegalInstruction`, `Halt`).
`run()` uses FrostJIT; `run(budget)` and `step()` use the reference interpreter
for exact instruction counts. `map`, `unmap`, `protect`, `read`, `write`,
`invalidate`, `reset`, `get_state`/`set_state` and register accessors complete
the API. `Source/FrostCPU/` is excluded from Bifrost builds; `make frostlib` /
`make lib-frost` builds `libfrostjit.a` from FrostJIT (without
`EmulatorBridge.cpp`), the interpreter, Memory/CPU support and
`Source/FrostCPU/`. The C++ examples and API reference are in
`Docs/Development/EMBEDDING.md` and `Docs/Development/JIT.md`.

Checked on this tree:

- `make -j12 USE_SDL2=1 USE_THUNK_GL=1 all lib frostlib test-frost-cpu`: build
  and archive pass; `frost_cpu_api: PASS` (links only `libfrostjit.a`).
- `make -j12 USE_SDL2=0 USE_THUNK_GL=0 all lib frostlib`: headless build passes.
- `make generated-check`: passes.
- `run_tests.sh --strict --filter 'jit|simd|fp'`: first run 113/114, with
  `jit_mt_publication` killed at its 120 s timeout while its script did a cold
  headless rebuild; after that headless build finished, the filtered rerun
  passed 1/1. So the focused suite passed 114/114.
- `run_tests.sh --no-jit --strict --filter 'jit|simd|fp'`: 96 passed, 18
  skipped, 0 failed (the skipped cases are JIT-only under `--no-jit`).
- CoreMark 1.0 (`Tests/Unit/coremark.elf`, 400000 iterations, pinned CPU 3,
  performance governor, four runs, all validated `e9f5 / e714 / 1fd7 / 8e3a /
  65c5`): baseline `245a62e0` median 23,442.76 iter/s vs this tree median
  23,847.89 iter/s (range 23,724.79-23,930.60). The +1.7% is within the earlier
  run spread and matches the step 1 result; no JIT code generation changed.

Limitation: `run(budget)` and `step()` do not use FrostJIT, because generated
code can chain blocks without returning to the dispatcher, so exact per-block
instruction budgets are enforced by the reference interpreter. The standalone
CPU returns events for SVC, BRK, faults, illegal instructions and HLT; it has
no syscall or guest signal-handler layer.

## FrostJIT host boundary: ExecutionContext (2026-12-17)

Step 1 of the CPU-library split. `Source/FrostJIT` no longer includes
`System/Core/Emulator.hpp`: `Runtime/ExecutionContext.hpp` defines the host
services the JIT and its C helpers use (guest memory, one interpreter step,
syscalls and the thunk SVC path, signal delivery, native libc lookup/run, vDSO
clocks, debugger poll, umask, ELF path, current JIT and renewal). Bifrost's
`Emulator` derives from it and implements those methods. `EmulatorBridge.cpp`
now holds `Emulator::thunk_syscall` (moved unchanged from
`InterpreterBridge.cpp`'s `jit_thunk_svc`), `raise_signal`, `vdso_clock` and
`libc_object_relative_offset`.

The compiled block ABI is unchanged: the second argument is still one pointer
in RSI, now typed `ExecutionContext*`; `CPU::jit_emu` is unchanged. No emitter,
IR pass, register-allocator, block-compiler, dispatch-cache or chain logic
changed; 36 files differ only in types, includes and call wrappers.

Checked: `make -j8 USE_SDL2=1 USE_THUNK_GL=1 all lib`, `make generated-check`,
and `run_tests.sh --strict --filter 'jit|simd|fp'` (110/114 first run: 3 stale
fixtures rebuilt with `make setup-tests`, and `jit_mt_publication` updated for
the new pointer type; all 4 then passed).

CoreMark 1.0 (`Tests/Unit/coremark.elf`, 400000 iterations, pinned CPU 3,
performance governor, four alternating trials each, all validated
`e9f5 / e714 / 1fd7 / 8e3a / 65c5`): baseline `245a62e0` median 23,442.76
iter/s (23,245.00-23,616.93), this change median 23,723.59 iter/s
(23,443.91-23,802.44). The +1.2% is inside the run spread, so no measurable
cost from the virtual `mem()` and other host calls on CoreMark; Phase 4 should
recheck a dispatcher-heavy workload (done in
[the epoch poll section](#single-threaded-loops-poll-the-preemption-epoch-2026-12-18)).

## Indirect dispatch in Android URI decoding (2026-12-17)

The [Melon input trace](../../../../Docs/archive/ANDROID_RUNTIME-history.md#melon-sandbox-input-stalls-2026-12-17)
led to a stock Android 15 `Uri.decode` benchmark. Both profiles sampled
ART at `libart.so` file offsets `0x8614c4`, `0x780b70` and `0x8be6f4`.
The first is a range check ending in a return. At the latter two the
generated indirect lookup appeared among the hottest sampled instructions.
These are block addresses. A sample on a jump can include earlier work.

For a 16-byte entry, `(pc & (mask << 2)) * 4` equals
`((pc >> 2) & mask) * 16`. The table now keeps `pc_mask` instead of
the old byte mask. The generated comparison and jump use the same scaled
address. The explicit shift and add disappear. The ART range-check block
went from 328 to 321 bytes. The full PC comparison, generation or epoch
checks, stop PC, nesting rule and single-thread budget are unchanged.
Insertion and retirement still use the entry index. The disk cache keys
on the build identity.

Against `5423bcc3` on a Ryzen 7 5800X3D, each pair alternated order in
a repeating ABBA pattern with fresh processes. Each call decoded
`a%20b%3Dc%26d%2F` repeated 256 times. Output hashes agreed. The JIT
change was the only difference within each pair. Counters include startup.
Times cover the loop, including the result hash. Values are median paired changes.

| Calls per process | Pairs | Retired instructions | Cycles | Thread CPU | Elapsed |
|---:|---:|---:|---:|---:|---:|
| 64 | 16 | −1.01% | +0.52% | −1.51% | −0.39% |
| 192 | 10 | −1.39% | +1.15% | +0.17% | −0.23% |

Instructions fell in all 26 pairs. The timing and cycle differences varied
in sign. There is no demonstrated reduction in input latency.

All 11 focused cache, dispatch, MT and indirect-call tests passed, including
disk replay and invalidation. A temporary test alternated two targets 4 GiB
apart before and after thread creation and matched QEMU. The single-thread
dispatch fixture with one million iterations retired 4.11% fewer instructions.
Three slow candidate runs appeared in an initial 12 pairs. In two further
40-pair runs on separate cores, one candidate and no baseline runs exceeded
340 million cycles. Median paired cycles changed by −0.35% and −0.40%.
The desktop and Melon remained active. No cause was isolated for those outliers.

## Reuse the existing block lookup during retirement (2026-12-17)

Retirement finds a block to unlink its edges, then erases that same
entry through the already-locked table iterator. The empty case still
updates retire history, links and dispatch caches as before. There is
no iterator across an unlock and no change to leases, edge lifetimes,
the retirement fence, or how slices are selected.

A December 12 Melon Sandbox trace had 125 ms of cumulative recycler
reader wait in one 158 ms app-swap gap. It motivated looking at held
work; it is not a current gameplay measurement. On local `63a2b4ac`,
the stock three-caller arithmetic pressure fixture reused chunks with
4 MiB (35 rounds and about 41,000 retirements in a diagnostic run) and
did not recycle at 16 MiB. Six cycle-sampled launches in each mode gave
230 recycler stacks out of 12,069 samples under pressure and none out
of 4,768 in the loose cache. Of the 230, 99 went through locked
retirement. The potentially large victim-list allocation and sort
already ran outside the lock.

With the same guest binary and disk cache off on a Ryzen 7 5800X3D,
two counterbalanced groups on separate sets of physical cores (12 and
16 pairs) checked elapsed time and process CPU separately from probes.
The diagnostic measures thread CPU inside the existing locked retire
slices, divided by the number of blocks retired. Median paired CPU
dropped 2.15% per retired block (22/28 lower, resampled 95% interval
-3.16% to -1.33%). The separate uninstrumented tight-cache runs used
0.67% less paired median user CPU, but the no-recycling control also
moved about 0.4% and neither elapsed comparison established a speedup.
The cold compile control was within its spread. No game was launched
for this change, and no change to stutters or frame time was measured.

Pressure and generation checks passed against QEMU using the same
unchanged fixture sources rebuilt as static musl executables, because
this QEMU rejected the stock static PIE files. The stock JIT,
generation, shared and per-thread invalidation, and disk-cache suites
also passed on the candidate.

## Read the pinned shift count directly in Android zlib (2026-12-17)

When a variable LSL, LSR or ASR uses BMI2, the count can stay in its
loop pin. The pin scan verifies the count survives each use and is
not the shift's own output. The normal legacy CL path, variable rotates,
and paths that need a separate copy keep their old lowering. Nothing
moves a guest write, load, guard, side exit or thread poll.

A December 14 Melon Sandbox v449 startup sample on `7d3e5522` gave
Android zlib's `inflate_fast` 7.1% cold and 6.9% warm of UnityMain cycle
samples between window open and first application swap. The sampled
inner loop's `LDRB w24` provides a count that the following variable
shift and subtraction both read. A replay of those original Android
zlib instructions on `c8bccbf4` still copied that count from RSI to RAX.
The repeated path now reads RSI directly: 48 to 47 host instructions and
228 to 225 bytes. The whole 716-byte block is unchanged because the
branch-alignment padding sits at entry instead of adding a repeated move.

On the Ryzen 7 5800X3D with the disk cache off, two balanced batches on
separate physical cores (20 and 16 pairs) gave -2.74% and -2.55% paired
thread CPU on that tagged loop replay; retired instructions fell 1.66%
in both. With the complete Android zlib API, a dynamic literal stream
retired 0.58–0.59% fewer host instructions and a fixed literal stream
1.74–1.75% fewer. The two literal workloads and the backreference control
did not establish a repeatable CPU-time change. Cold per-block compile
medians moved -1.19% and +1.28%, within their paired spread.
These are decompression measurements, not Melon startup times or FPS.

FrostJIT ran the tagged AOSP library and matched QEMU in all three input modes.
The independent 37,632-case shift oracle checked count aliases, W/X
widths, flags, overwrites and the forced CL path. The stock JIT and
persistent-cache suites passed. Three separate launches of the tagged
zlib harness agreed on output with cache recording, replay and verify
requested; this harness's final report did not expose replay-hit counts.

## Shorter bitfield masks in the matrix loop (2026-12-17)

A low-field AND in bitfield lowering now uses the same width-aware
immediate encoder as other integer operations. Masks of one through
seven low bits fit a positive x86 sign-extended imm8, shortening the
instruction by three bytes. The 8/16-bit MOVZX forms, wider masks and
guest NZCV handling are unchanged.

In a one-worker Clang -O3 Linux CoreMark profile at `9ceaf0b4`, the
two matrix inner blocks (`0x402440`, `0x402508`) accounted for 113 of
601 JIT samples. The build still creates a pthread at one worker:
these blocks use the multithreaded repeat path. Its load faults can
observe incoming NZCV, and the repeat poll can leave generated code,
so the single-thread countdown rewrite was not extended to it.

At `0x402508`, two masks (0x0f and 0x7f) each ran 2,916 times per
CoreMark iteration in a one-instruction-per-block QEMU trace. The
27-instruction repeated x86 path shrank from 130 to 124 bytes, and
the whole emitted block from 519 to 513 bytes. The other matrix block
kept its original size and the flag pack, loads and polls stayed put.

With cache disabled, 40 alternating pairs of 10,000 iterations split
across two physical cores gave median paired user CPU changes of
-1.37% and -1.83%; both interquartile ranges and the combined 95%
resampling interval crossed zero. The two cold compile controls gave
+0.30% and +0.15% per-block medians inside their own variation. This
establishes smaller generated code, not a runtime or compile-time gain.

CoreMark CRCs matched native and QEMU. Independent QEMU controls
matched 67,500 bitfield cases including both widths, aliases, and
forced non-RORX mode, plus 26,026 countdown/flags cases. Existing
fixtures already cover the masks and their register pressure cases.
The stock JIT and cache suites passed. The exact CoreMark cache
replayed 2,327 entries and verified 2,333 against fresh compiles
with no byte, typed or shape mismatches.

## Fold unsigned 32-bit AND masks into the host instruction (2026-12-17)

For a plain AND with a zero-extended 32-bit mask, a 32-bit x86 AND is
the full result, even when the guest result is X. The constant lookup
and adjacent single-consumer lookahead share the new unsigned range.
The flag-setting path still distinguishes W and X NZCV. Masks with
live upper bits keep their old path.

The Clang-built CoreMark parser at guest PC `0x403200` uses
`AND w11,w10,#0xffffffdf`. In the promoted block at `0x4031f0`,
three x86 instructions (11 bytes) become two (7 bytes); the emitted
block goes from 474 to 470 bytes. In the Lean block at `0x403200`,
the emitted block goes from 140 to 135 bytes. The same parser site
executed 2,960,000 times in a 2,000-iteration QEMU trace of this binary.

At 14,000 fixed iterations, the CoreMark workload retired about 0.26%
fewer host instructions in all 48 matched pairs across two physical
cores against `dc471d5b`. Paired CPU time was +1.44% and +0.51% with
interquartile ranges crossing zero. The cold-compile control also
did not establish a repeatable change.
These short runs check a workload and CRCs, not an official score.
A separate GCC-built C block uses both an imm8 and an imm32 with the
new lowering, while the signed X mask's 64-bit encoding is unchanged.

QEMU and the native CoreMark run agree on the CRCs. A 6,912-case QEMU
comparison covered full-width results, masks, aliases and NZCV.
The stock JIT and disk-cache tests passed. CoreMark cache replay had
2,332 hits; verify had 2,334 hits and no byte or typed mismatch (one
different shape excluded from comparison).

## Avoid copying a source for an immediate rotate (2026-12-17)

A nonzero immediate rotate whose host result and source occupy different
registers now uses BMI2 `RORX`. The same-register, zero-count and no-BMI2
paths keep their previous encoding. A W result still clears the upper
half, the compiler's NZCV handling stays the same, and the bitfield
extract path shares the instruction encoding.

The exact 44-Arm NDK r30 mixed loop goes from 183 to 182 x86 instructions,
with its 6,137 emitted bytes unchanged. The checked-in zstd 1.6.0 decoder
runs its XXH64 block at guest PC `0x406f80`: the repeated path, including
the existing epoch check, goes from 51 to 47 x86 instructions and its
whole emitted block from 612 to 608 bytes. Decoding the same 19.4 MB
corpus reproduced the original bytes.

Against `b03eb096`, both 24-pair counter runs on different physical cores
retired fewer instructions in every pair: about 0.49% for mixed and
0.55% for zstd. Paired CPU results ranged from +0.84% to -2.48% for mixed
and +0.06% to -1.84% for zstd; each interquartile range crossed zero.
The matched cold-compile control also did not establish a timing change.
This is a code-size/instruction win on the named paths, not a speed or
game FPS claim.

The W/X test, a 1,152-case QEMU oracle for widths, aliases, counts and
NZCV, the stock JIT suite and disk-cache regressions passed. The Android
runtime warmed 4,967 entries and verified 4,965 with no byte or typed
mismatch (one differently shaped entry excluded from comparison).
The supported emulated Haswell and forced non-RORX path also passed.

## Keep more mixed-workload FP values in registers (2026-12-17)

In the NDK r30 mixed Android benchmark loop, a standalone indexed packed
FMA can use its lane broadcast as the tentative result rather than copy
the old accumulator first. The NaN guard and original pins are unchanged.
The signed fixed conversion feeding a later indexed FMA now reads its
mapped GPR directly. Where its result is going to a full vector pin, the
scale supplies zero upper lanes to the scalar multiplication.

The repeated path went from 186 to 183 x86 instructions for the same
44 guest instructions, and the full emitted block shrank from 6,158 to
6,137 bytes. The candidate retired 1.46% fewer host instructions in 24/24
matched pairs. The loop shape used less guest thread CPU in earlier
matched runs, but the final CPU and cold-compile controls did not show
a repeatable change. These are workload-specific instruction reductions,
not a game FPS estimate.

A competing reuse of a previous broadcast removed a shuffle but restored
the accumulator copy. A separate three-op region folded a vector copy into
two indexed FMAs and reached 181 instructions, but did not consistently
beat this shorter change on elapsed CPU time. Neither trial was kept.
QEMU matched the four mixed inputs and independent indexed-add/subtract
and signed fixed-point tests, including aliases and upper vector bits.

## Remove a redundant W-form carry copy (2026-12-17)

The register forms of x86 ADC and SBB clear the destination's upper half
when they write 32 bits. FrostJIT no longer emits a second instruction
to clear it when lowering AArch64 W-form ADCS or SBCS. The arithmetic,
flags, destination aliasing and discarded WZR results stay the same.
This does not remove the separate IR zero-extension.

Matched x86 disassembly showed one fewer host instruction for each op,
including the WZR forms. The stock carry and same-operand tests, the
64-bit multiply/carry control, and a focused upper-half/flags check
matched QEMU under both JIT builds, the interpreter and JIT verification.
Disk-cache verify recorded and replayed 17 translations with no mismatch.
No runtime speedup was measured.

## Respect guest rounding in FRINTI and FRINTX (2026-12-16)

Both engines rounded these instructions to nearest-even even after a guest
changed FPCR.RMode. FRINTX also missed FPSR.IXC. The scalar JIT now keeps
nearest-even inline when FPCR permits it, with the exact step for other modes,
flush-to-zero and NaNs. The interpreter and the vector helper share the guest
rounding, signed zero and cumulative flag handling.

Comparing the interpreter alone would miss the bug. QEMU matched both engines
in the original 720-case check, the 3,520-case regression (including aliases),
and 7,680 generated cases with randomized signs, exponents and fractions.
All 2,520 loop fixtures matched too, including 13 JIT mode checks per fixture.
The new binary did not reuse the old disk records and replayed 3,075 new records
with identical output.

An unconditional scalar interpreter step was over 13× slower in a tight
round-and-add loop. The guarded candidate kept the default mode close to
baseline: median thread CPU over ten matched pairs was 53.72→54.61 ms for
FRINTI, 53.18→53.25 ms for FRINTX and 53.27→52.60 ms for the FRINTN control.
Non-default scalar rounding takes the exact step. No game timing was measured.

## Translate Linux SDL audio callbacks (2026-12-16)

The dedicated Linux SDL audio worker used the interpreter even when the game
used FrostJIT. A private run showed about 90% of callback CPU time in Vorbis
decoding. While a callback decoded audio, the game could wait at `SDL_LockAudio`
before it ever reached the graphics swap. The worker now uses FrostJIT's
multithreaded dispatcher with the callback return address and a bounded check
between dispatches. Locking and the ownership of the callback buffer did not
change. The inline path, Android audio, and `--no-jit` still interpret.

An offline SDL fixture, not a game launch, decoded the same music and coin
files on the Ryzen 7 5800X3D using glibc 2.44 and the dummy audio device. Each of
four alternating pairs started a fresh process and compared 32 buffers of 2,048
frames. The guest and mixer ingress matched all 262,144 bytes every time.

| Callback wall time | Interpreter worker | FrostJIT worker |
| --- | ---: | ---: |
| First callback, range | 133.07–136.49 ms | 15.25–15.91 ms |
| Later callbacks, median | 17.30 ms | 0.368 ms |
| Later callbacks, p95 | 27.13 ms | 0.749 ms |
| Later callbacks, maximum | 35.41 ms | 1.012 ms |
| Maximum sampled audio lock, range | 82.98–86.38 ms | 0.020–0.028 ms |

None of the 124 later callbacks in either build exceeded the 46.44 ms buffer
period in this fixture. The revised worker wasn't run in Neverball, so these
numbers don't establish a gameplay or FPS gain.

## Relocate the multithreaded self-loop stop PC (2026-12-15)

A multithreaded self-loop compares its own guest PC with a callback sentinel on
entry. The recording proof used to reject that block because the shifted compile
changed the embedded low 32 bits. The emitter now labels that four-byte field.
The proof checks both instructions and all other bytes; the installer checks the
compare's encoding and fills in the new block's own PC. Untyped fields still
need the existing proof. Normal JIT emission and the epoch poll are unchanged.

In the file-backed fixture, the five-instruction guest loop installed a 269-byte
translation at `0x1000000c` and `0x700000000c`. The previous byte comparison
rejected it at both addresses. The fixture checks the loop result and confirms
the loop's own relocation record instead of relying on cache hits from libc.
The disk-cache suite and JIT verifier passed.

On the Ryzen 7 5800X3D (CPU 3), paired warm-cache Android SQLite and zlib
controls did not resolve a timing change. SQLite (26 pairs) was +1.17% guest
thread CPU and +0.76% wall by paired median; zlib was -0.76% CPU and -1.00%
wall. This restores cache coverage; it is not a measured startup win.

## Group static branch targets in multithreaded code (2026-12-15)

Generated direct jumps and calls still load a single atomic target. A code lease now allocates
the words in groups of 16, so eight fit on one 64-byte cache line. The indirect branch table,
single-thread jumps, preemption checks and publication rules did not change.

The comparison used the same ARM64 SQLite 3.44.3 binary (Android NDK r30, Clang `-O2`, API 21)
on a Ryzen 7 5800X3D, pinned to CPU 3, disk cache off. An in-memory 192-row inventory ran
updates, grouped and window queries, a join, sorting, deletion and rollback. One sleeping
thread enabled the multithreaded JIT path; this was not a contention benchmark. After 16
warm-ups, the harness measured thread CPU for 430 batches. Each batch had to match the native
control’s row digest (`8f68d4fc4c9c223f`). Baseline and candidate alternated
order in fresh processes. Percentages are medians of paired changes, not ratios of medians.

| Guest thread CPU | Before | After | Paired change | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| SQLite, multithreaded path | 662.57 ms | 609.50 ms | -7.89% | 9/10 |
| Same workload with performance counters | 702.47 ms | 673.22 ms | -5.04% | 8/10 |
| SQLite, single-thread control (170 batches) | 239.05 ms | 232.78 ms | +0.12% | 3/6 |

Whole-process user cycles fell 4.53% in the counter run (9/10 pairs); retired user
instructions changed by +0.04%. In separate AMD IBS runs of 500 batches, 486 of 1,808
sampled loads branching between translated blocks missed L1 data cache before the change,
compared with 287 of 1,882 after it. These samples include indirect branches; they are
not percentages of time. An Android zlib mixed-input control was inconclusive: 6/8
faster pairs, with the middle half of paired changes spanning -13.39% to +5.99%.

The JIT compile timer in eight separate 100-batch SQLite pairs went from 133.68 to
139.06 ms (paired +2.80%, 4/8 faster, middle half -6.40% to +9.90%). This did not
resolve a compile-time change. A 24-pair repeat was +0.49% paired (116.945 vs 117.040 ms,
10/24 faster, middle half -2.55% to +4.30%). With about 24,100 edges, estimated JIT metadata grew
from 6.3 to 7.0 MiB, including 2.0 to 2.8 MiB of edge storage. Median emitted code
was 4.67 versus 4.68 MB; both builds reported zero fallbacks.
The extra storage covers shared ownership, alignment and partially filled groups. In a
separate 1 MiB code-cache stress test, the median observed peak for edge storage across
three runs of `jit_cache_generations` rose from 0.5 to 0.6 MiB. Both finished at a median
of 0.3 MiB. For `jit_cache_pressure`, the median sampled peak rose from 0.4 to 0.7 MiB
and the exit estimate from 0.2 to 0.4 MiB. These are 10 ms samples and rounded allocator
estimates, not hard limits or process RSS.

The compaction test retains one target while removing the other 15 edge records in its
group. The target keeps its address, value and cold exit until the final owner releases it.
Publication, fork, small-budget recycling, disk replay and shifted verification passed.
This measures a compiled database workload, not game startup or frame rate.

## Drop the redundant mask before NEON word narrowing (2026-12-15)

Plain 32-to-16-bit XTN and XTN2 already discard the upper bits with a
left shift before sign extension and packing. Skip the four host
instructions that built and applied a mask. Saturating variants and
FPSR.QC are unchanged.

On the Ryzen 7 5800X3D (CPU 3), the fixed-input Android narrowing kernel
used 13.02% less thread CPU by paired median (20/20). Its compiled block
went from 414 to 391 bytes. The 1080p RGB565 pipeline also emitted 23
fewer bytes in its encoder block but showed no repeatable end-to-end
change (+0.75% paired CPU, 10/20); the unaffected 16-to-8-bit control
was flat. Fixed input and output agreed with native and QEMU. A mismatch
in the original generated-input setup was present in both emulator builds
and was not used for timing.

The focused narrowing oracle passed 48 forms, including aliases and
saturation controls. The selected suite passed 116 differential fixtures,
15 threaded runs and one active-optimization run.

## Reuse a pinned address across tagged NEON memory operations (2026-12-15)

Some single-threaded self-loops load and store a Q register at the same guest
base, with FP work in between. Reusing a live, unchanged base avoids spilling
the temporary. Both memory instructions still normalize and check the address
and retain their original fault sites and recovery.

On a Ryzen 7 5800X3D (CPU 3, performance governor), a compiled Android
add/FMA kernel used 8.60% less thread CPU by paired median in 16 runs, winning
14 pairs. Its add and FMA bodies each lost three executed host instructions
and 13 bytes. A separately compiled affine workload did not improve clearly
(1.93% less CPU, 9/16 wins); the out-of-place control was effectively flat.
These are kernel timings, not a game or application speedup. Outputs matched
QEMU and, for finite cases, native XMM-only references.

The focused independent check matched 450 ordinary executions against QEMU.
The final predicate kept all measured hot bytes identical and passed
116 differential fixtures, 15 threaded checks and one active-optimization
check. The selected regression run excluded seven explicit fault or
invalid-access fixtures; the independent review checked emitted recovery
paths, not runtime faults. Original memory guards were unchanged.

## Fold single-use immediate TST masks (2026-12-15)

A materialized mask used only by TST can become the host instruction's
immediate. Masks below 128 use byte TEST (no false sign bit). W tests
use the low 32 bits; X tests require the exact sign-extended imm32. The
register form and guest NZCV bookkeeping are unchanged otherwise.

In the unchanged Android r30 CoreMark guest, the published `crcu16` block
at image offset `0x3f64` shrank from 648 to 585 bytes and 179 to 169 decoded
x86 instructions. The only instruction changes were ten constant loads
and register tests replaced by ten byte-immediate tests. A static wrapper
around those exact guest `crcu16` bytes used 61.015 vs 60.636 ms thread CPU
for 3.5 million calls; median paired change −0.64%, faster in 18 of 20 pairs
(Ryzen 7 5800X3D, CPU 3, disk cache off; QEMU and a scalar model agreed).
A second 20-pair wrapper run repeated the paired median reduction (−0.69%,
13/20 faster). The 245,000-iteration whole CoreMark run had +1.93% median
paired throughput (3/6 wins), then +2.47% in four repeats (4/4, −2.47%
paired process CPU), all five CRCs checked. The spread is too wide to
promise a whole-program gain. A 24 MB zstd documentation corpus used
0.84% less paired process CPU (7/10, equal compressed bytes), and the
wrapper's full-process compile timer was flat (6.155 vs 6.185 ms,
1,172 blocks each).

The independent W/X NZCV corpus and the JIT differential, threaded and
persistent-cache suites passed. The cache relocation and countdown
fault-frame checks were included.

## Skip dead flag saves in recorded arithmetic (2026-12-15)

Use the existing dead-NZCV scan when recording and checking a shifted block, but stop at
any memory access. In the [Android r30](../../../../Docs/archive/perf/android-coremark-cache-2026-12-15.md)
`crcu16` body, `TST; CSEL` often leads through only shifts and XORs to another `TST`.
The three records together need 5 flag packs instead of 16, 1,227 bytes instead of
1,370. No change to the uncached path, fault recipes, limits or record format.

Ryzen 7 5800X3D, CPU 3, Clang 21 `-O3`, separate populated caches against `a8a059f1`.
A 3.5-million-call loop around the same compiled `crcu32` used 3.89% less thread CPU
(8/8 pairs). A second build varying code placement with 16 different C preambles
kept the gain (median 3.39%, both run orders per preamble). Calling the unmodified
`core_bench_state` 50,000 times used 2.63% and 5.19% less CPU on 32- and 128-byte
inputs (12/12 each), but was flat at 666 bytes. All digests matched the native control.

The fixed 9×9 matrix caller slowed 1.51% (18/24 slower on repeat); 32×32 improved
3.54%. Both inner loops were unchanged apart from relocated addresses. Across
16 preambles both differences fell within 0.1% by median. The fixed regression
still matters. Whole 220k Android CoreMark was inconclusive (+0.57% paired,
4/6 faster). In 32 additional diagnostic pairs, first-record compile time was
45.97 vs 45.99 ms and replay 9.65 vs 9.50 ms. No general speedup claimed.

## Reuse the pinned countdown in disk records (2026-12-15)

The experimental disk cache used to restore the per-trip NZCV store and zero-bit test in
[the two Android matrix loops](#keep-single-thread-countdown-flags-out-of-memory-2026-12-14).
Apply the same single-thread scheduling rule when recording and checking a shifted address.
Each recorded loop keeps both load guards. The hot path loses four instructions per trip;
the complete blocks grow by 91 bytes each, including entry and fault handling. No change
to cache-off code generation, the record format or Carry thresholds.

Ryzen 7 5800X3D, CPU 3, Android NDK r30 Clang 21 `-O3`, separate warm caches.
Against 29ad1843, six counterbalanced CoreMark pairs at 220,000 iterations went from
17,179 to 17,711 median iterations/s. Median paired gain: 2.25% (six wins, 0.85–3.74%).
All five CRCs matched. Whole-process CPU time fell 1.53% in the median pair (four wins).

On 0fcba53b, isolated `matrix_test` batches used the same seven- and ten-instruction
inner loops as that binary. After 1,000 warmups, the 9×9, 16×16 and 32×32 batches
(18,000, 5,000 and 600 calls) took 12.6%, 15.8% and 23.2% less thread CPU time
by paired median. All 12 pairs per size improved; result hashes matched a native control.
For short 9×9 processes (1,000 warmups and one more call), median process CPU time
was 89.66 vs 89.65 ms on first record and 60.15 vs 59.83 ms on replay. No clear
startup change. These measurements do not cover games.

`jit_countdown fault` checks both loads on trips one through four, including the guest PC,
fault address, registers and NZCV. The disk-cache suite exercises recording, reuse and
comparison with fresh code. The separate moved-address test still passes.

## Keep guarded disk hits eligible for Carry (2026-12-15)

A cached ARM64 block with two word loads, a compare and a forward branch had
a 22-byte stub at the end of its 453 bytes. A chained entry wrote the block PC
there and jumped back to byte 40. The two fault exits already wrote the actual
instruction PC (block start and start + 4) before calling `jit_fault_step`.
The extra stub prevented the replay installer from counting entries at byte 40.

When recording a guard with no inline entry PC store, keep the prior call-out
requirement across that one helper. The recorded block now has 431 bytes. A
different helper can still require the PC stub. No change to page checks,
registered fault sites, the guest PC relocation, thresholds or cache format.
Keeping the inline case unchanged matters: an earlier trial bypassed an existing
common entry and lost 140 eligible records on the compare workload below.
The final change lost none, and touched none of the 91 records containing
both this fault helper and another helper call (5,962 matched records).

### Warm replay, not cache-off performance

Compared against b4c4350a on a Ryzen 7 5800X3D, CPU 3, alternating build order,
separate experimental disk caches enabled with Carry and default thresholds.
One short recording per build before timing. No game or frame-time measurement.
Percentages are medians of the paired changes, not ratios of rounded medians.

* Android NDK r30 Clang 21 `-O3` CoreMark, same ARM64 ELF (`3f225922e78c`),
  220,000 iterations, four pairs in AB, BA, BA, AB order: **14,485 → 17,415
  iterations/s**, +19.18% (+13.49, +22.90, +26.55, +15.46%). All five CRCs
  matched in every timed run. A separate short diagnostic saw 1,055 → 2,072
  budgeted blocks and 41 → 73 promotions. The 3,000-iteration recording
  and diagnostics were too short for scores and are excluded.
* Compiled C byte-table scan, 137 bits, eight pairs: `-Oz` has a guarded byte
  load and forward exit before an unconditional back edge, 49.02 → 24.19 ns
  per call (−52.09%, 8/8). With promotion deferred beyond the run, the
  reduction was 9.16%. A separate 256-function `-Oz` bank with outlined
  calls took 44.66% less time (10/10). The `-Os` form was nearly flat
  (25.31 → 25.05 ns); the shapes are not interchangeable.
* Across 128 distinct compiled comparison bodies, equal and unequal keys
  took 17.33% and 15.19% less time; mixed keys took 13.87% less (12/12
  each). With every call checking a fallback token, 5.14% less (11/12).
  A different mixed integer/FP workload across four seeds matched QEMU
  and was flat (cache hits +0.26% time, cache off −0.17%, 12 pairs each).

### Cost and verification

A short 128-function list workload, about 6,050 translated blocks, 12 pairs:
median aggregate compilation time while recording 51.34 → 51.215 ms, files
2.62% smaller. Replay installation took **9.705 → 10.33 ms** (+4.20% paired,
slower in 10/12); first call per function 7.99 → 8.36 µs. Roughly 1,336 →
2,481 blocks got a counter but only two promoted in either build. Short
workloads can pay this cost without seeing a throughput gain.

The new load case in `jit_carry_follow` distinguishes a proven replay hit from
a promotion. Tested both load PCs and saved registers/flags across the
single- to multithread transition, software checks and native fault recovery,
including file-backed SIGBUS. The disk suite checked shifted proofs and
relocation across 4 GiB. Old and new builds used distinct fingerprints in
one cache directory. Carry, publication, invalidation, pressure and generation
tests passed, as did 119 differential fixtures and 19 threaded oracle runs.

## Pass registers from hot Carry side exits (2026-12-14)

A hot scalar loop still writes its full architectural state when a side branch leaves it.
It now publishes each guest register once. The slot can offer the host copies that
survive the branch's flags pack and take the target's register entry. A revoked link,
a target with a different layout and a memory fault still use the existing safe paths.
This changes neither the set of loops Carry forms nor the disk cache format.

Tested on a Ryzen 7 5800X3D, CPU 3, performance governor, disk cache off, against
8195a617. An Android NDK C harness called the same ARM64 Android `libz.so` used in
the Melon Sandbox startup profile. It inflated three 128 KiB streams through the
ordinary ABI with nonzero input/output pointer tags and an idle guest worker. Each
call checked the decoded size and Adler-32; output digests matched QEMU. Times are
main-thread CPU time after warmup, alternating order.

| Stream | Stock median | New median | Median paired change | Faster pairs |
| --- | ---: | ---: | ---: | ---: |
| Backreferences, 160 inflates | 92.10 ms | 85.35 ms | −7.66% | 14/15 |
| Backreferences, 300 inflates | 174.81 ms | 160.32 ms | −8.75% | 11/11 |
| Dynamic literal-heavy, 160 inflates | 86.93 ms | 87.71 ms | +0.36% | 6/15 |
| Fixed literal-heavy, 1,100 inflates | 213.24 ms | 213.98 ms | −0.47% | 8/15 |
| Dynamic literal-heavy, one guest thread | 79.74 ms | 79.82 ms | +0.60% | 7/15 |

A longer dynamic-literal control was +1.67% in 11 pairs (middle half −1.71% to +2.17%).
With 12 trials in balanced three-way order, removing duplicate stores but withholding
the copied registers was −0.38% paired (6/12). The full change was −6.93% against
stock and −5.87% against cleanup alone, both 12/12. Other streams did not show
clear changes. Register passing accounts for the backreference result.

The separate NDK r30 mixed integer/FP/NEON workload was −0.94% paired (10/16,
middle half −1.75% to +1.35%; all four seeds matched QEMU). This is not a
measured mixed-workload gain. No launch or gameplay frame time was measured.

The backreference stream's hot `inflate_fast` block at guest 0x11648 shrank from
838 to 794 host code bytes, removing four duplicate guest register stores on each
edge to 0x11690 and 0x12188. A live MT jump cell for 0x11674 moved from the ordinary
entry to the one after two loads: x12 in R13 and x30 in R14. The literal-heavy
version of the loop shrank from 824 to 759 bytes; fewer duplicate exit writes did
not give a repeatable timing gain. An early trial restricted to unconditional loops
matched the short compiled scanner but did not reach this zlib path: its terminal
guest instruction at 0x116c8 is `b.cc`.

Both versions compiled the same four hot-header variants on the backreference input.
Across 15 matched timed compiles the final header's median increased from 20.83 to
21.52 µs, a paired +0.70 µs; all header invocations together were +0.36 µs paired.
The literal-stream controls showed no clear increase in total header compile time.
A separate compiled three-exit scanner's 8-record run improved 2.18% in 10/12
pairs; longer scans showed no clear change.

Verified with 119 differential fixtures and 19 threaded oracles. The hot region
tests additionally check 256 precise fault exits, ordinary and side exits, direct
entries into the middle, and 64 revoke/remap rounds. Differential replay itself
does not select these MT regions.

## Keep the LDADD result in a register (2026-12-14)

A successful native `LDADD` with a fault exit can pass the old value directly
from RCX. For example, after `lock xadd [rax],ecx` the compiled sum loop now
uses `mov r14,rcx` instead of a stack store, reload and copy. The access checks,
fault site, locked operation and subword extensions are unchanged. Subtracting
user-mode instruction counts at 1 and 101 million updates gave 28.00 versus
26.00 host instructions per iteration.

These are synthetic counter tests, not game timings. Both builds included
the CAS correction on top of 3f48e0fe. Clang compiled the same C atomic
fetch-add loops with `-O3 -fno-unroll-loops -march=armv8-a+lse`. Both used
`LDADDAL`, even when the C code discarded the old value. Workers ran on
separate physical cores of a Ryzen 7 5800X3D, starting with CPU 3. The JIT disk
cache was off. Timings cover the loop after warm-up, not process startup.
Each run checked final values and, where used, the sum of all old values.

Median paired throughput changes, with alternating order:

| Counter | Workers | Sum old values | Discard old values | Pairs per loop |
| --- | ---: | ---: | ---: | ---: |
| Shared | 4 | +21.68% | +11.03% | 10 |
| Shared | 8 | +12.33% | +8.11% | 10 |
| Private | 1 | −1.66% | +1.39% | 12 |
| Private | 4 | +0.87% | +3.20% | 12 |

The shared loops won all 40 pairs. The private single-thread sum was slower
in 11 of 12 longer pairs; the middle half ranged from −2.08% to −0.86%.

A separate control placed both versions of the single-thread sum at the
same 17 loop offsets modulo 64, six pairs per offset. Padding ran only
before the loop, not on the back edge. Across 102 pairs the median was
−0.21% (41 faster); per-offset medians ranged from −1.57% to +0.52%.
Placement affects the result but doesn't rule out a small private-counter
slowdown. The release adds no padding.

Adding eight rounds of independent xorshift work per update left one-thread
throughput flat but roughly doubled shared throughput at four and eight
workers in eight more pairs each. This sensitivity to the work between
updates rules out a single speedup estimate. The combined CAS and LDADD
build passed 119 differential fixtures and 19 threaded checks.

## Read the current expected value for CAS (2026-12-14)

On 3f48e0fe, a retry loop copied the value it loaded into X1, then ran
`CASAL X1,X4,[X5]`. The copy updated R12, but the emitter loaded the expected
value from the stale X1 slot in memory. The host comparison failed and returned
the old value. The guest compared that result with its original load, saw a
match and left the loop without incrementing the counter.

The reduced case in `test_lse_inline` starts X1 at 5 and memory at 41. Before
the fix the old value was 41 and memory stayed at 41. Reading the current
mapping instead gave 41 and 42, matching QEMU. A separate `CAS XZR` check
compares against zero rather than SP. Both checks failed on the original
build and passed with the fix.

In `test_atomic_stress` built with AArch64 GCC `-O2 -march=armv8.1-a+lse`,
eight threads each incremented a shared counter 3,000 times. One original
run ended at 10,579. Disabling either self-loops or in-place pin writes
restored the expected count. The fixed build reached 24,000 in all four
runs with both optimizations on.

## Broadcast cached NEON lanes directly (2026-12-14)

In the compiled Android mixed loop at 0x86c, `dup v23.4s, v18.s[0]` went from
`movdqa xmm0,xmm6; pshufd xmm0,xmm0,0; movdqa xmm12,xmm0` (14 bytes) to
`vpshufd xmm12,xmm6,0` (6 bytes). The shuffle reads the source before writing the
destination. The two-lane 32-bit form still clears the upper half, and byte, halfword
and uncached forms are unchanged.

Against 0b151b1b on Ryzen 7 5800X3D, CPU 3, disk cache off, the median paired change
in guest thread CPU time was −0.54% (11 of 16 faster). Across four separate counter
runs per build, median retired host instructions fell 0.89% and cycles fell 0.14% for
the whole process. This is a code-size reduction, not a demonstrated speedup.

The checkout build matched the timed binary byte for byte. All four mixed seeds matched
QEMU outside the timestamps. The generated native SIMD and alias tests and a separate
check of every affected lane with equal and distinct registers matched QEMU, including
with the vector cache disabled.

## Fold positive CMN constants into a compare (2026-12-14)

When only the flags of `ADDS` survive, `cmp x,-k` gives the same N, Z and V as adding k and
sets x86 carry to the inverse of ARM carry. The emitter and fold-ahead scan both require
`1 <= k <= INT32_MAX`. This excludes zero (wrong carry) and the W signed minimum (wrong
overflow), and keeps the negative representable as a sign-extended imm32. The fault recipe
still uses the original ARM addition. A live sum still needs an add.

In Android CoreMark's state parser, `cmn w11,#11; b.ls` at 0x3b48 went from
`mov eax,11; add r15d,eax; cmc; jbe` to `cmp r15d,-11; jbe`. Both exit paths lost two
more carry flips. Counting both tails, the observed 0x39b4 and 0x3aa8 translations shrank
from 386 to 377 and 331 to 322 bytes. The two previously measured CRC blocks kept their size.

Against e6f9c51c on Ryzen 7 5800X3D, CPU 3, four alternating pairs of the Android r30 Clang 21
`-O3` ELF (245,000 iterations, disk cache off) retired 1.49% fewer host instructions in every
pair. Median throughput was 18,707 vs 19,126 iterations/s. Paired throughput changes were
−0.55%, +2.38%, +2.10% and +1.05%; median paired cycles fell 0.67%. All five CRCs matched.
The instruction reduction was consistent; the timings don't establish a general speedup.

`jit_imm_flags_zext` checks a direct unsigned branch followed by a flag read with both widths,
including zero and the imm8 boundary. `jit_nzcv_fault` covers recovery after a CMN.

## Keep allocated registers across immediate shifts (2026-12-14)

The immediate shift path used the same flag helper as the variable-count fallback. That
evicted RAX, RCX and RDX, although the encoded count needs no fixed register. Use the
register-preserving flag helper for immediate counts only. NZCV still gets saved when
live, and the variable-count path is unchanged. The GCC 16.2 `-O2` and Clang 23.1.5
`-O3` select-and-shift fixtures each lost two stack spills and two reloads. Two hot
`crcu16` translations lost 26 static frame references between them.

On Ryzen 7 5800X3D, CPU 3, two counterbalanced pairs of the same NDK r30 Clang 21
`-O3` Android CoreMark ELF (245,000 iterations, disk cache off) went from 17,478 to
19,052 median iterations/s against 60be965c (+9.01% median paired). Retired instructions
fell 0.83% and cycles 7.72%. All five CRCs matched in every run. Two earlier pairs without
the unzip change also won (+5.49% and +9.94%). The Linux GCC `-O2` control did not show a
clear gain; its hot guest translations were unchanged. No game performance claim.

## Use shifts and packs for cached NEON unzip (2026-12-14)

Cached `UZP1`/`UZP2` on full-width byte or halfword vectors sign-extends the selected
halves and packs them in source order. The selected values already fit the destination
lanes, so the pack cannot saturate. The two sources are read before the destination is
written, including when they alias. This replaces mask building and shuffles with five
XMM instructions for `UZP1` or three for `UZP2`, down from eleven. Narrow and uncached
forms are unchanged. The separate table-lookup candidate is not in this change.

On Ryzen 7 5800X3D, CPU 3, sixteen counterbalanced pairs against 81797813 measured
guest thread CPU time on plain C fade, quantization and alpha compositing kernels.
The median paired reductions were 34.54%, 46.43% and 22.67% for GCC 16.2, and
36.92%, 52.18% and 10.83% for Clang 23.1.5, both at `-O3`. The unchanged
table-lookup control was effectively flat. One Clang intrinsic loop uses `ADDP`
after the unzip where GCC uses `ADD`; the former took 0.51–2.08% longer across
four loop placements. These are cache-resident kernels, not game frame times.

The checkout binary matched the benchmarked trial byte for byte. The unzip
alias and QC regression matched QEMU with default, immediate Carry, Carry-off
and vector-cache-off settings. Eight focused checks, 119 differential fixtures
and 19 threaded oracle runs passed.

## Keep single-thread countdown flags out of memory (2026-12-14)

Android NDK r30 CoreMark's two hot integer matrix loops (`0x2eb4`, `0x2f7c`) saved NZCV after
`SUBS` and tested the saved zero bit at `B.NE`. Lean now moves the pinned decrement past the
independent integer arithmetic so x86 can branch directly. The disassembly loses four instructions
and 21 bytes in each hot loop. Both load guards stay in place. The cold guard keeps incoming flags on
the first pass or reconstructs the previous subtraction's exact flags on later passes. Multithreaded
blocks, Carry side exits and disk recording keep the original lowering.

Compared with 0e463807 on a Ryzen 7 5800X3D, CPU 3, six counterbalanced pairs of the same dynamic
Android binary at 245,000 iterations went from 17,595 to 18,043 median iterations/s. The median paired
gain was 2.56% (six wins, +0.47% to +4.07%). All five CRCs matched. A separate cycle-sampling comparison
put the two blocks at 14.1% of baseline samples and 10.4% with the change. AMD IBS found few
data-cache misses in either version. Neither measurement is a claim about game frame times.

`jit_countdown` matches the two original AArch64 loops and checks the sum, indices, counter and
published NZCV for 36 cases. It passed under QEMU, the interpreter and both JIT builds, including
with self-loop chaining disabled. The integrated build passed 12 focused runs, 119 differential
fixtures and 19 threaded oracle runs.

## Clear upper lanes on mixed FP writes (2026-12-14)

The compiler-generated Android mixed integer/FP/NEON loop replaced six pairs of `xorps; movss`
with six 128-bit `vinsertps` instructions. The VEX form reads only the scratch result, not the
old destination. Applying this to every scalar block slowed two scalar controls, so only blocks
with packed FP arithmetic or fused multiply-add use it.

Against 309cd807 on a Ryzen 7 5800X3D, CPU 3, 16 alternating pairs reduced median warm batch
time from 163.040 to 155.848 ms (14 wins; median paired change −6.275 ms). Whole-run user
instructions fell from 4.559 to 4.446 billion. Eight paired runs each of cull, collide, anim
and skin with and without vectorization gave median paired changes from −0.36% to +0.59%.
Outputs matched QEMU. These are kernel measurements, not game frame times.

The rebuilt checkout with the precise-fault fix, flag-preserving shifts and mixed FP write
change was also tested against 309cd807. On the same compiled Android mixed binary, 16
counterbalanced CPU 3 pairs reduced median warm batch time from 165.129 to 146.707 ms
(11.2% less time, 16 wins; median paired change −18.090 ms). Whole-run user instructions
fell from 4.559 to 4.181 billion. All 32 result buffers matched QEMU; the integrated build
passed 118 differential fixtures and 19 threaded oracle runs.

## Read adjacent disk translations together (2026-12-14)

A warm run of the static AArch64 zstd CLI spent 2.61 ms of 3.21 ms of lookup time reading
records. After two adjacent requests, read up to 8 KiB starting with the second record.
Keep equal-age records in input order during compaction rather than sorting the payload
by hash. Each thread keys its buffer by the opened index and file descriptor. The index
format, CRC, instruction and dependency checks are unchanged.

Sixteen alternating pairs on a Ryzen 7 5800X3D, CPU 3, used the same checkout build
relinked with the baseline or candidate cache code. The change was based on `88f5b279`.
The checked-in zstd 1.6.0 compressed that revision's 50,313-byte CacheRecording.cpp
on stdin with `-f -T1 -q -c -1 -`. Every output matched QEMU byte for byte.
Median process wall times (ms), with a separate JIT cache per build and pair:

| Cache | Before | After | Faster pairs |
| --- | ---: | ---: | ---: |
| Off | 59.927 | 59.633 | 12/16 |
| Empty | 70.166 | 70.030 | 9/16 |
| Warm segments | 48.699 | 46.178 | 15/16 |
| Warm after merge | 48.160 | 45.420 | 16/16 |

Merge preparation was not timed as a warm launch. Three candidate preparations
needed a second process because the first exited before the background merge finished.
In a separate compacted-cache sample, pread calls fell from 3,965 to 489 for 3,965 and
3,958 hits respectively, but read volume rose from 3.38 to 3.78 MB. Scattered access
can waste read-ahead. This measures CLI startup and compression, not Android frame times
or an empty OS file cache. The disk-cache suite passed, including relocation, damaged
records and concurrent writers. A scratch test reopened a different file on the same
descriptor and thread and checked that no buffered record crossed opens.

## Keep guest-directed signals off the recycler (2026-12-14)

The worker inherited the creating thread's signal mask. A host handler on the worker could queue a signal
without interrupting a blocked guest syscall. Block asynchronous signals before creating the worker, leave
host faults and abort alone, then restore the caller's mask even if creation fails. If blocking fails, recycle
on the caller instead.

The worker test failed on the inherited mask before the fix. It checks the actual thread at entry, forces a
creation failure, checks the caller's mask and delivers a process signal during a wait. In four separate ARM64
guest runs, each after 79 recycling rounds at 1 MiB, SIGUSR1 ran the guest handler and interrupted poll with EINTR.
This checks the recycler, not every host thread.

## Select the current register layout before linking edges (2026-12-14)

Between compaction slices the serialized compiler could collect a new block's edges using a register layout
from the old tables. Publication set the correct bank on the block, but the edges already held the wrong layout.
`collect_edges` now marks the bank before reading the layout. The `jit_cache_compaction` test reuses an index
in both tables with different layouts and checks the outgoing edge before publication.

## Use one guarded trip for FMA countdowns (2026-12-14)

The exponent check in `f146e748` rejected even infinity times one. Instead run the first trip with normal
grouped or individual guards. If a guard fails, its cold return sets a private frame slot before resuming
at the original continuation. A later clean pair cannot clear it. Helpers can overwrite scratch, so reload
the latch into XMM1 only after the guarded trip. The fast arm never uses XMM1 for arithmetic. Both arms
share the original SUBS, NZCV handling, vector writeback, chaining, stop/epoch checks and backedge.
A fresh entry resets the slot and proves the current values again, including after an interrupt.

A successful trip means there is no NaN in any accumulator. A NaN cannot disappear within the chain.
With invariant multiplicands the exact fused product is finite or an infinity of fixed sign for each
instruction and lane. A finite product cannot make an existing infinity NaN even if it would overflow
when rounded separately. Once an infinite product occurs the accumulator stays at that infinity: a later
opposite infinite product would already have triggered replay on the first trip. This also excludes
zero times infinity. No product is evaluated separately, and there is no speculative extra FP work.

On a Ryzen 7 5800X3D, the eight-FMA XMM diagnostic previously emitted 38 hot instructions with 16
copies (`e623747a`), then 13 without copies on the finite path (`f146e748`). Repeats without replay now
take 12 instructions: PTEST/JNE, eight FMAs, SUB/JNE. Whole block sizes including replay: 2909, 3109,
3013 bytes. The first trip still pays for the copies and guards.

Repeated entries, 12 counterbalanced triples on CPU 3, thread CPU time per entry in ns, output checks
against QEMU. All three builds include the same unrelated local changes. The last column is the median
paired change from the exponent check. This hand-written loop is a diagnostic, not game frame timing.

| Inputs | Trips | e623747a | f146e748 | First trip guarded | Change |
|---|---:|---:|---:|---:|---:|
| Finite | 1 | 5.90 | 6.13 | 5.90 | −3.7% |
| Finite | 4 | 10.61 | 7.92 | 7.22 | −8.7% |
| Finite | 16 | 29.57 | 18.79 | 17.45 | −7.3% |
| Finite | 64 | 114.89 | 63.46 | 62.33 | −1.8% |
| Finite | 4096 | 6561 | 3815 | 3718 | −2.5% |
| +∞ × 1 | 1 | 5.87 | 6.10 | 5.87 | −3.7% |
| +∞ × 1 | 4 | 10.61 | 12.21 | 7.23 | −40.7% |
| +∞ × 1 | 16 | 29.57 | 34.02 | 17.47 | −48.6% |
| +∞ × 1 | 64 | 114.83 | 124.83 | 62.30 | −50.1% |
| +∞ × 1 | 4096 | 6558 | 7412 | 3715 | −49.9% |

The quiet-NaN and signaling-NaN mixtures still replayed, within 0.3% of `f146e748` at each count.
A separate post-trip scan cost 9–12% on short finite entries. Testing the frame slot on every backedge
cost 4% on long finite entries. Keeping the latch in XMM1 between trips avoided both costs.

Six additional counterbalanced triples against both builds used the same guest binaries, with QEMU
outputs as the oracle. Compared with `f146e748`, compiled C 64², 128² and mixed workloads changed by
+0.26%, −0.80% and +0.38%. Long finite NEON changed by +0.21% (−41.26% vs `e623747a`).
The separate indexed 4×4 tile changed by −0.04% (+4.9% vs `e623747a` despite identical loop bytes).
There is no demonstrated speedup on compiled matrices or games.

The ST/MT fixture checks exact bits on stable and opposite infinities, invalid products, signaling NaN
and a late indexed single after clean pairs. Signal stress interrupted the selected loop and mixed replay.
Pre-existing guest rounding, flush-mode and FPSR discrepancies with QEMU are not fixed by this change;
the FPCR/FPSR edge corpus matched the unmodified JIT.

## Use the broadcast register for indexed vector FMA pairs (2026-12-14)

For two independent by-element FMLA/FMLS results, FMA213 writes over the temporary broadcast,
not a guest pin. The indexed FP32 inner loop of Clang's four-row 128×128 multiply dropped from
49 to 39 executed x86 instructions per backedge: four instead of eight register copies, two
NaN checks instead of four. The hot body shrank from 270 to 216 bytes; including cold replay
the whole block grew from 2,242 to 2,350 bytes.

On a Ryzen 7 5800X3D, eight counterbalanced rounds timed the same C source built for AArch64
and native x86 with 128-bit vectors. A warm batch of 512 products took a median 95.18 ms native,
162.73 ms without grouping, 172.61 ms with the original grouping and 131.08 ms with indexed pairs
(72.6% of native throughput). The new version beat both JIT controls in all eight rounds.
Relative to the original grouping, paired median thread CPU time also fell by 13.5% at 96×96
and 15.9% at 160×160. At 64×64 the compiler unrolled heavily and spilled registers; there was
no clear gain. Outputs matched QEMU and a scalar fused reference for two input seeds.

The sampled Solar Smash translation replay found one qualifying Unity block among 42,382 starts.
Its promoted form used register mirrors and kept individual checks. The matrix result does not
establish a gameplay speedup.

## Share NaN checks across adjacent vector fused operations (2026-12-14)

A full-width FMLA/FMLS chain updating one accumulator can test the last result: another fused update
cannot turn a NaN lane back into a number. Two independent non-indexed results instead share one
unordered compare. Keeping the original operands pinned until that check lets the cold path replay
each instruction in order. A trial that saved the old accumulator and updated its pin in place
didn't consistently help. No wider vectors or relaxed FP rules were needed.

On a Ryzen 7 5800X3D, 12 counterbalanced runs of register-only loops measured by thread CPU time
put the eight-FMA FP32 loop at 2.713 to 1.631 ns per iteration (34.0% to 56.6% of native throughput)
and an indexed 4×4 matrix kernel at 5.750 to 3.765 ns (63.4% to 96.9%). The references used
128-bit vectors. These are specific kernels, not a full matrix multiply or a game frame.

Keeping the original sequence for recovery costs space. Across five sets of 512 short functions each,
including a half-width control, emitted bytes rose from 2,542,249 to 2,661,033 (+4.7%). First-touch
wall time was effectively flat (−0.5% median paired, 18 of 32 faster). In the deliberately exceptional
set, a signaling NaN on every call made 32 warm single-trip sweeps 8.8% slower at the median.
Mixed-lane and alias tests matched the previous JIT. Its existing signed-zero and FPSR differences
from QEMU in mixed FP tests are not fixed here.

## Batch disk-cache compaction writes (2026-12-14)

The compactor still keeps the same records in the same order. It checksums each rewritten
header and body, collects up to 256 KiB of output at a time, then writes the index, syncs
the file and renames it as before. A record at least as large as the batch is written on
its own. A failed write still leaves the old cache in place.

On a Ryzen 7 5800X3D, nine counterbalanced pairs merged the same 235,000 records under
a 256 MiB budget. Median completion time fell from 610 to 360 ms; process CPU time fell
from 488 to 226 ms. Write calls fell from 235,003 to 866. The compacted files were
byte-identical across all 18 runs. The disk-cache suite passed recording, warm reuse,
relocation verification, corruption recovery, tight budgets and competing writers.
This measures a background disk merge, not first launch or gameplay.

Four separate offline microG Settings controls on the RX 7600 took 2,845 ms to the first
GPU frame with caching off, 4,001 ms when recording to an empty cache and 2,458 ms when
using the populated cache, as medians. The private cache budget was 256 MiB; these
controls forced immediate compaction to exercise it rather than using the normal
15-second delay. The recorded launch still needs work. No game or user account was used.

## What still makes an empty disk cache slow (2026-12-14)

Sampled one in 101 calls to finish recording in a scratch build running offline microG
Settings. Of 1,792 samples on the app's main thread, the second, shifted compilation
used 68% of sampled recording time. Submitting the finished record used 8%. This
breaks down the recording stage, not all time before the first frame.

A scratch allowlist for more straight-line integer operations almost quintupled
single-emission records in the small dispatch fixture (512 to 2,317 in separate
runs) but lifted coverage in microG only from about 153k to 156k records. A separate
verify launch checked 155,191 single-emission candidates and found no mismatches
against the shifted compiler. Four matched cold launches with normal delayed
compaction had medians of 3,988 ms baseline and 4,004 ms candidate to the first GPU
frame; two of four were faster, and the median paired change was +0.2%. The wider
allowlist is not included.

A separate sample of 1,364 rejected block shapes had 422 with an interior ADRP,
337 ending in BL, and 163 ending in BLR. These three account for about two-thirds
of the rejected shapes in that sample. ADRP writes a page-relative address, and BL
and BLR write the return PC to X30. The next single-emission path needs to preserve
that address information through IR and code generation; simply widening the
allowlist cannot prove those values relocate. Keep the shifted compiler as the
verification reference, including loads on both sides of the 4 GiB boundary.

### Keep PC-derived values relocatable (2026-12-14)

The recorder keeps ADR/ADRP and BL/BLR link values as relocatable immediates
instead of folding them into ordinary constants. The recorder and installer
both require the block's file offset and PC to agree in their low 12 bits.
Terminal calls keep their existing branch behavior, including reading the
old X30 before BLR X30 writes its link. Ordinary compilation and the cache's
default setting stay unchanged. Shape checks and the shifted-compile fallback
remain in place.

Six alternating pairs on the Ryzen 7 5800X3D and RX 7600 used offline microG
Settings, a warm Asgard broker, an empty private 256 MiB JIT cache for each
launch, and the normal compaction delay. Median app-process start to
`APP_WINDOW_GPU` fell from 3,692 to 3,499 ms (candidate faster in all six;
median paired change −4.86%). Median time to the window-open marker fell
from 2,445 to 2,326 ms. Three uncontended warm pairs were effectively flat (+0.4% paired median).

A separate verbose verify run found zero shifted-compile mismatches in
220,916 single-emission candidates and zero stored-record mismatches;
48 differently shaped blocks were counted separately. `jit_disk_cache`
passed with the address arithmetic and direct/indirect return-address
checks below and above 4 GiB; both placements also passed under QEMU.

### Promote disk-cache hits sooner (2026-12-14)

An eligible reused Lean block now promotes to Carry on entry 5,120 instead of
16,384. A fresh translation still defaults to 2,048, and the explicit
`BIFROST_CARRY_AFTER` override is unchanged. A file-backed forward branch
stayed Lean at entry 5,119 and promoted with zero budget left on entry 5,120.
An override of 257 moved the same boundary to 256/257. The disk-cache and
Carry regression suites passed.

Four alternating warm microG Settings pairs on the RX 7600 went from
2264 to 2253 ms to the first GPU frame, with two wins for each threshold.
Separate verbose runs promoted 489 / 489 blocks at 16,384 and
1,196 / 1,195 at 5,120. JIT compile time across those six-second launches was
668.35 / 640.19 ms and 682.69 / 667.51 ms respectively.
That confirms earlier promotion, not a repeatable startup or gameplay win.

### Remember Carry hotness between launches (2026-12-14)

An eligible cached block that earns Carry at the full default budget journals
a small hint by backing-file offset and threading mode. Compaction carries the
hint on the checksummed Lean record. Later launches validate the record as
before, then give up to 128 remembered blocks a 256-entry budget instead of
5,120. The Carry code is recompiled in the normal dispatcher and is not saved.
Explicit thresholds and verification do not replay the history.

The targeted test saw no promotion at 5,119 on first reuse, then promotion at
5,120. After a restart it saw no promotion at 255 and promotion at 256.
Cache merge/reopen retained the hint; damage to the journal checksum fell
back without early promotion. The disk-cache and Carry regressions passed.

Six alternating warm runs on the RX 7600 measured offline microG Settings from
process start to its first GPU frame. The median moved from
2263 to 2213 ms, faster in 4/6 pairs (median paired change
-1.78%). A separate verbose restart gave 128 blocks shorter entry
budgets. These are launch measurements, not gameplay frame timings.

## Reuse normalized addresses for adjacent Q accesses (2026-12-14)

In six held-out Android pairs against the pair-only build, this cut 128×128 matrix time by 5.82% and 64×64 time by 1.12%; the mixed loop was flat. The 128×128 loop went from nine masks to four and kept all nine gates. Tag-off hot code was byte-identical in both checked loops.

## Share tagged vector pair address guards (2026-12-14)

On the Ryzen 7 5800X3D, 10 matched pairs with compiler-generated NDK r30 workloads cut median paired time by 4.4% for the Android mixed loop and 6.0% for the 64×64 matrix. The 128×128 matrix loop had no eligible Q pairs and was unchanged in disassembly. These are kernel timings on the then-current local build, not game FPS.

## Keep registers live in selected Carry loops (2026-12-14)

In an isolated replay of the 14-instruction Melon Sandbox IL2CPP probe loop at RVA `0x4750000`, median paired thread CPU time changed by **+0.44%, +0.66%, −9.98%, −18.97%** at 40%, 70%, 85% and 95% synthetic table occupancy respectively (16 alternating pairs per case versus the pre-change build, QEMU-checked results). These are lookup costs, not game frame times. The lighter two cases kept the ordinary path after profiling. Profiling adds a translation even on rejection. Across 24 paired runs, median total translation CPU time for this header went from 27.1 to 40.4 µs at 40% occupancy and from 27.6 to 43.0 µs at 85% occupancy.

## Record eligible Lean blocks from one emission (2026-12-13)

On b4c44da0 with a 256 MiB private cache, four paired offline microG Settings launches used a warm Asgard broker,
unmodified system SDL and a virtual display on the RX 7600. From app_process64 spawn to APP_WINDOW_GPU, cold recorder
medians went from 4,163 to 3,839 ms. Each pair saved 294–455 ms. The immediate warm launches measured 2,337 vs
2,346 ms; a cache-off control was about 2,695 ms in both builds. This reduces, but does not remove, the cost of
recording. It does not establish a warm speedup, first input time or gameplay benefit.

A separate cold run took the single-emission path for 140,498 of 249,524 records. A fresh verify process checked
140,562 candidates against shifted recompilation with zero disagreements. In a scratch mutation test, moving a
candidate guest PC by four bytes produced 240 disagreements in 515 candidates. Record format v5 is unchanged.

## Keep incoming flags when a scalar SIMD word can still trap (2026-12-13)

The successor scan used to look past any `FP_SCALAR` other than compares and flag readers. With bit 30 set the
decoder can assign that class before execution rejects the encoding. After `cmp x9, #1` with x9 zero, a branch
to `.inst 0xffffffff` followed by another compare delivered SIGILL with NZCV = 0 instead of 8. The scan now stops
at this class when bit 30 is set. Some valid scalar SIMD instructions also stop it; the scalar FP allocation path
and execution of the instructions themselves are unchanged.

The added `jit_nzcv_fault` probe failed without the guard. With it QEMU, the interpreter and the JIT agreed over
84,701 faults. In a cold compilation replay the guard left the Melon and Neverball samples unchanged; Unity and
SuperTux 2 together lost six proofs and grew by 226 bytes including alignment. No game timing claim.

## Separate block frame planning from emission (2026-12-13)

`Compiler/BlockFrame.cpp` takes over the final operand scan and cache selection from `translate_block`.
The call stays after IR validation and dumps, before Carry profile setup and the prologue. Frame sizing,
the retry reset bound, vector-before-FP order, register planning, emission and publication are unchanged.

Against 9044e0d6, a same-address replay matched all 26,439,712 emitted bytes for 72,727 Melon loading PCs.
Unity, Neverball and SuperTux2 matched too, including the same missing Unity body. The checks included chain
and loop offsets, flag dependencies, verification stores and inline ranges. Tests covered both frame layouts,
tagged and plain addressing, Carry, pins and cache switches, 118 differential and 19 threaded cases, 26 focused
tests, disk cache reuse, the multi-latch host test and 21 QEMU comparisons in each of two modes.

Across three release link layouts on a Ryzen 7 5800X3D, median paired cold lookup time changed by −0.35% in
48 Melon pairs (bootstrap interval −1.55% to +0.04%) and +0.01% in 30 Unity pairs (−0.36% to +0.74%).
Neither showed a clear wall-time or p99 regression. This was a source split, not a gameplay optimization.

## Keep short tagged scans with multiple backedges together (2026-12-13)

A three-backedge Melon header scan previously split into 6, 4 and 4 guest instructions. The bounded same-page region
keeps the eligible repeats local without skipping the lease checks. If the next iteration would overwrite the flags before
any consumer or fault, a proven recipe reconstructs them only on expiration; without a recipe, the poll keeps the packed
flags. Deferred repeats and the terminal edge commit flags before the dispatcher can deliver a pending signal.

Against the standalone NZCV fix on a Ryzen 7 5800X3D, the unchanged header-scan replay took 17.23% less time across
16 matched pairs, and the nonzero-tag version took 14.19% less. Both won every pair. Lookup, field-copy, plain metadata
and short CoreMark controls showed no clear time change. These are headless replay results, not frame times.

The suite passed 118 differential and 19 threaded checks and the cache suites. The dedicated host test verifies the
state at the direct return from a taken backedge, including live flags, dead-on-repeat flags and the FP fallback, in
both frame layouts. Expanded synchronous-fault and mixed-search checks matched QEMU.

## Preserve NZCV when a loop faults before setting new flags (2026-12-13)

An access at the head of a loop can fault before the next flag-setting instruction. The signal handler must see the
flags from the last executed backedge. Treat faultable memory operations as uses of incoming NZCV during loop
liveness analysis, even when the successful path would overwrite those flags before explicitly reading them.

A targeted regression faults the second iteration of load, store and multi-backedge loops, checking the handler's
guest PC, address, flags and counter. The old release fails all three new cases immediately; the fix matches QEMU
across the expanded 84,700-fault suite. This is a correctness fix, independent of region formation.

## Cumulative Melon cold compile and code replays (2026-12-13)

Clean release builds at `07223b2e` and `1a4e8e6a` were compared directly on a Ryzen 7 5800X3D.
The baseline already includes the fresh-register invalidation optimization. The replay of 72,727 tagged Melon
addresses took 6.79% less wall time (40 alternating pairs, 38 wins; 95% interval 5.73–7.72% less).
Median times were 335.70 and 311.70 ms. User cycles fell 7.09%, per-lookup p99 fell 4.22%, and emitted code
fell from 27,424,511 to 26,433,435 bytes. The 40,000-address Unity control took 7.20% less wall time (16/16).
No guest code ran in those cold compilation measurements.

Separate headless execution replays used the unchanged Melon functions on controlled inputs, with 16 matched
pairs across two cores. Median elapsed time fell 14.96% for the module scan, 11.18% for the field copy, and
7.51% and 6.75% for the two record lookups. Results matched QEMU and the independent lookup oracle. Tagged
metadata timing was weaker (2.01% less, 10/16); a separate placement sweep measured 2.07% less. The plain
metadata control was 2.17% slower in its original layout and 0.34% slower in the placement sweep, with no
consistent increase in process cycles across layouts. These per-path results cannot be added or treated as
FPS, startup or frame-time gains. A controlled whole-game comparison of these endpoints did not run because
the RX 7600 was already busy before launch.

## Initialize scratch stack offsets once per compiler (2026-12-13)

In a cold replay of 72,727 distinct tagged IL2CPP addresses on a093d556, the compiler cleared 3,392,624 slot
entries and reassigned 640,578. There were only 3,266 stack-slot lookups. Offsets depend on the register number,
not the block. The frame scan stays, as does the lazy sentinel for v32. Forced Carry also exercised 727 direct
reads from exit code. All 26,433,435 emitted bytes matched in the default trace at common host addresses.

On a Ryzen 7 5800X3D, 72 paired cold replays across three link layouts took 1.01% less wall time
(median paired change; 48 wins; bootstrap interval −1.75% to −0.41%). Per-lookup p99 was inconclusive.
The Unity executable-section control took 0.84% less time across 72 pairs. In 18 GNU pairs each, Neverball
took 0.54% less time and SuperTux2 was inconclusive. These are translation times, not execution or FPS.
A separate version also removed write-only LRU timestamps. It shrank each compiler by 16 KiB on this host,
but gave up the IL2CPP gain and increased lookup p99 by 1.41% against fixed slots alone. Left out.

Tests: common-address output checks on four corpora and seven Melon control modes, including no chain-skip
and software guards; 118 differential, 19 threaded and 26 focused tests; disk-cache suite; 20 QEMU compares
under each of two configurations. A host check covered v33 through v4095 on the core and a new worker, plus v32 reset,
invalidation and the switch to multithreading on the core.

## Share the guard for tagged integer pairs (2026-12-13)

Same-instruction tagged GPR LDP, STP and LDPSW reuse the checked effective address and one full-span bounds and page check.
The two native accesses and their fault sites stay separate. The 16-byte shared guard is emitted only on tagged cores.

On the Ryzen 7 5800X3D, the unchanged Melon metadata comparison replay took 5.74% less time across eight placement variants
(12 of 16 paired wins) and 6.35% less on a second core (eight of eight). Retired instructions fell about 8%. The tagged
header scan, lookup and field-copy replays also improved; the plain comparison showed no repeatable change. These are
replay results, not measurements of menu frame times or startup time. The clean release passed 118 differential fixtures,
19 threaded oracles, 13,491 targeted guard checks, userfaultfd, tagged fault, recycling and disk-cache checks.

## Drop the consumed branch scratch before reusing RAX (2026-12-13)

In a cold replay of 72,727 distinct tagged IL2CPP addresses from a loading trace, 6,801 stack stores saved only the
value just tested by a terminal zero or bit branch. Neither exit read it. Releasing that scratch after TEST or BT
removed 6,738 four-byte stores and 63 seven-byte stores. Loop alignment added 144 bytes, so emitted code fell
from 27,430,117 to 27,402,868 bytes. These are static sites, not dynamic executions. Cold replay and a branch loop
showed no clear time change. Test: `jit_branch_flags` checks the taken and fall-through results, NZCV and source.

## Build next-use lists on first demand (2026-12-13)

Of 72,831 compile attempts for 72,727 tagged IL2CPP PCs, 72,379 had neither pins nor register mirrors. Those recorded
576,318 scratch reads but only one block consulted the lists. A prototype rechecked the pin mask during eviction and
missed this very block: temporary operand pins are not planning pins. Use the list state instead. Across 22 paired
replays, all 264,047 next-use queries and emitted bytes then matched. On a Ryzen 7 5800X3D, the 64 default Melon
cold replay pairs saved 1.14% median time through publication (43 faster; 95% bootstrap interval 0.60 to 1.76%).
Unity, Neverball and SuperTux 2 control samples also favored the change. Immediate Carry used the eager path and
showed no clear difference. These are translation replays, not gameplay timings.

## Reuse last-use information without register mirrors (2026-12-13)

The 72,727-PC tagged IL2CPP cold replay needed no register mirrors. The 72,831 compile attempts, including retries,
avoided clearing 820,310 lists and inserting 433,473 values. With the empty vector-plan skip in both builds, median paired
time through publication fell 1.08% (35/48 faster, 95% bootstrap interval 0.49–1.82%) on a Ryzen 7 5800X3D. Neither
batch alone established an improvement to p99. Branches with implicit readers keep the existing release order.
These results cover compilation, not playing the game.

## Skip empty FP and vector cache plans (2026-12-13)

The stack-slot scan ruled out both planners in 71,633 of 72,831 compile attempts in a replay of 72,727 previously unseen
Melon Sandbox IL2CPP PCs. A separate check ran the original planners and found no cache admitted in those cases.
On a Ryzen 7 5800X3D with Android tagged addressing, 24 alternating pairs went from 312.70 to 302.37 ms median through
publication (3.63% median paired saving); separate links saved 2.98% in 16 pairs. The latter p99 result was inconclusive.
Emitted bytes and selected block metadata matched with host addresses held constant. These are cold JIT costs, not frame times.

## Skip IR scans without candidates (2026-12-13)

The atomic check also records whether a register destination repeats and whether the block has a ZEXT.
Skip both dead-store scans without a repeated destination, and skip width analysis without a ZEXT.
Clear stale inputs of folded immediates during backward liveness. Don't compact an unchanged instruction list.
BIFROST_NO_DSE still disables only the second dead-store pass.

On top of 07223b2e plus local changes, a headless Android-tagged replay compiled 72,727 distinct IL2CPP addresses
from a Melon Sandbox load in their first-seen order. The compiler retried 104 blocks at code chunk boundaries.
Of 72,831 optimizer calls, 41,400 needed no dead-store scan and 52,979 needed no width analysis. On a Ryzen 7
5800X3D, optimizer time fell from 37.64 to 29.96 ms in 12 alternating pairs with stage clocks. Without stage clocks,
median lookup through publication fell from 321.43 to 309.48 ms (33/36 pairs faster); per-lookup p99 fell from
14.09 to 13.89 us (25/36). These are compilation measurements, not frame times or the duration of an in-game freeze.

All emitted sizes matched per address. IR bytes and counters matched on the replay and 158,321 decoded blocks
from IL2CPP, libunity, Neverball and SuperTux 2 under six forwarding/DSE configurations. The isolated optimizer
saved 13–18% on those samples. Verification passed 118 differential and 19 threaded checks plus 12 focused tests.

## High multiply and variable shifts (2026-12-13)

In a sampled IL2CPP bit-count loop's tail, SHLX avoids spilling and reloading a byte to
free CL. That function ran 7.66% faster (18/18 pairs) in a headless replay. The change
also keeps one operand of UMULH/SMULH in its assigned register instead of forcing RCX.
This preserves live flags and spills only live values displaced by RAX and RDX.

On a Ryzen 7 5800X3D, replaying the original lookup with synthetic tables at 40/70/85%
occupancy in threaded, tagged-address mode cut median paired time 3.58/4.94/5.06%
(48 of 54 pairs faster). Batch p99 changed by −2.52/−2.56/−5.41%. These are 2,000-lookup
batch averages, not individual calls or game frames. Actual table occupancy is unknown.

## Keeping the field temporary in a register (2026-12-13)

A sampled IL2CPP copy wrote its temporary to guest CPU state 17 times on the hot path. One pin
reduces that to one store on exit. The promoted block fell from 2,671 to 2,238 emitted bytes.
On a Ryzen 7 5800X3D, the unchanged 39-instruction block replay with TBI and threaded execution
ran faster in 20/20 paired trials: median time −7.66% on CPU 5 and −8.93% on CPU 3, process
instructions −5.01%. The separate module-scan control changed +0.06% (16 pairs). No loading
or gameplay gain measured. Dropping R12 at fault exit failed the four new register checks.
Allowing Carry register entry and the pin simultaneously corrupted a live base register.

## Tagged stack offsets without a mask load (2026-12-13)

The displaced stack accesses in the header walk's prologue and epilogue fetched a mask for
each access. Reuse the gate scratch for the low-byte count after LEA. The pointer, gate,
software checks, recovery and non-BMI2 path are unchanged. The byte write avoids the size
of a full immediate but can introduce partial-register dependencies on other hosts.

Against the preceding tagged-loop change, on a Ryzen 7 5800X3D the 20,000-scan replay
took 2.42% less time (median paired, 24/32 faster, four guest addresses) and 2.00% fewer
process cycles despite 3.17% more instructions. Nonzero heap tags saved 1.60% (13/16).
A synthetic STP/LDP loop with TBI enabled saved 20.44% with an ordinary SP and 20.30%
with a nonzero top byte (8/8 each). Plain mode changed by −0.23%. No frame-time claim.

Moving tag removal to the slow path saved more on the scan but cost 203% on the tagged-SP
loop. A full-width count slowed a length-10 filter by 2.63%; the byte count instead measured
−1.66% and −0.97% on lengths 10 and 11 (24 pairs each). QEMU, default and header-mask runs
matched across all 256 SP tags and 8,192 second-page LDP faults. Intentionally truncating
that LDP to 28 bits selected a mapped alias and the probe correctly failed with zero faults.

## Tagged scalar accesses and short loop exits (2026-12-13)

A headless replay called an unchanged ARM64 ELF program-header callback with 307 synthetic modules,
2,991 headers and a hit in the last module. It exercises a stripped-down scan, not an exception, a whole
unwind or a frame. Forty pinned, counterbalanced triples across four guest addresses on a Ryzen 7 5800X3D
timed 20,000 scans each. Median times were 182.92 ms before, 177.71 ms with tagged-loop alignment, moved
fault tails and in-place NZCV reconstruction, and 166.08 ms with zero-offset BZHI, inverted integer-loop exit
and short epoch back edge too. Median paired savings were 8.36% over the original (39/40) and 5.45% over
layout alone (40/40). Whole-process retired branches fell 6.4%; branch misses did not improve. Setting
nonzero top bytes on the header pointers retained an 8.41% gain over the original in a separate 16 triples.

An epoch jump on its own slowed several array checks. With the combined changes the tagged early-exit
array checks at lengths 10–13 were 3–12% faster than layout alone. A plain length-11 result of +3.62%
split 4/8 each way and did not repeat (−0.13%, 16 pairs); the other plain medians stayed within 0.5%.
Results depend on layout, host, tag mode and workload; no gameplay or other-host speedup is implied.
Checked against QEMU for all data tags, scalar widths, loop exits and fault NZCV, with the mask fallback
also forced. Differential, threaded, recycling and persistent-cache checks passed.

## Keep hot dispatch entries across larger retirements (2026-12-13)

Two earlier offline Melon Sandbox starts reached the first-use prompt. The main thread fell 9,884 and 13,359
retirements behind. Each time it cleared its local caches and looked up 5,510 and 4,828 unchanged native entries
in the same long swap gap, waiting 57 and 58 ms on those reads. Those were not gameplay measurements.

Headless checks replayed those counts against a populated cache, not the game. With 16,384 slots instead of
4,096, neither replay needed any of those shared lookups. In six paired trials per case without a competing
writer, the median time to drain the ring and revisit those entries fell from 411 to 149 us and from 362 to
147 us. With only 128 entries to revisit it rose from 6 to 33 us and from 6 to 45 us. These comparisons forced
each size before enabling the larger ring by default for shared code caches of at least 128 MiB. They do not
predict a frame rate or the duration of a whole cleanup. The threshold is a rollout choice, not a measured
break-even point. `BIFROST_JIT_LARGE_RETIRE_RING=0` restores the old capacity.

Each large ring adds 128 KiB to the shared core until quiescent release. A thread a full ring behind must still
wipe its caches: the writer may have replaced the first unread address before it advances the head. The
publication test covers this interleaving, both capacities and a change of owner with a lower cursor.

## Give the cache recycler its own turn (2026-12-13)

Slicing metadata work reduced waits for publishers but made the calling thread do the entire round. It could still hold
a guest function and so could not acknowledge the new epoch before returning. With no spare chunks a real compiler could
run out the 100 ms drain grace while the caller was still compacting. A lazy MT worker now retires and compacts, taking
the compiler and table locks for one slice at a time. It never acknowledges an epoch. A failed lease now closes the old
tail even if a smaller block would fit there. A temporary first-lease miss no longer exhausts the generation. Both
conditions reproduced in a host probe. A late first lease also sets the rewind cursor for a staged retry.

All comparisons below are headless against the previous sliced-table patch on the same working tree. These are medians
of per-run statistics, not guarantees. With a full 512 MiB buffer, 1,097,192 synthetic entries and a registered owner
returning through `translate_entry`, the caller returned in 35.6 us instead of 169.61 ms; the longest concurrent
serialized lookup went from 169.58 to 0.28 ms. A separate lease probe saw the grace expire in all eight baseline runs and
none of the eight paired worker runs. First safe lease: 173.56 to 24.79 ms; clearing only the chosen chunk cut the reset
itself from 3.27 ms to 40 us. The batch still took 181.64 instead of 169.61 ms while serving 1,468 instead of 46 peer
lookups. Peak RSS was 4.8 MiB higher. Fork still waits for a complete round. Stopping an obsolete worker between slices
avoids finishing a migration just to discard it, but destruction still has to free the tables.

A separate 1,029,120-entry probe drove a staged publisher and reader throughout the round. Copying the immutable list
of sealed pcs outside the lock, migrating 1,024 buckets instead of 2,048 and pruning 48 pages instead of 96 gave shorter
maximum holds in 8/8 pairs (0.453 to 0.271 ms); a 1,536-bucket trial had longer p99 waits. With a fixed 1,400 operations
per client the last finisher improved in 5/6 pairs (208.94 to 194.02 ms). Under no-sleep saturation, fixed 1,500 operations
on one publisher and two readers, the total grew in 4/4 pairs (32.89 to 34.27 ms) and publisher maximum rose from
0.36 to 0.49 ms. This targets latency, not universal throughput.

In eight alternating `jit_mt_compile.elf 8 4000 4` pairs with 8 MiB and four compilers, the maximum `translate_block`
time fell in seven pairs (1.338 to 0.857 ms). Median temporary lease waits went from 732 to 0; one worker run still
had 465. Process elapsed was mixed (497.6 vs 493.4 ms). No post-change game comparison was made.

The tiny-cache control revealed a different problem: at 2 MiB eight threads could consume the remaining space while
the worker slept for a waiting compiler. Below 4 MiB the worker now yields once instead. In three subsequent pairs the
2 MiB worker logged 0, 7,068 and 0 temporary misses instead of 91,560, 84,374 and 79,220 before tuning. Across 15 final
pairs (1, 2, 4, 8, 16 MiB) both versions produced correct guest results with no overflows, budget fallbacks or renewals.

## Rebuild cache metadata between publications (2026-12-13)

A game trace showed one 70.1 ms table wait during side-table compaction. The recycler now switches to fresh side tables
and rebases the surviving blocks a slice at a time. A prototype that snapshotted every shard's keys and looked them up again
shortened the stalls but took 304 ms for a 185 ms round. The bucket cursor avoids that second walk. It restarts a growing shard
and skips entries already in the new bank. The new bit fits in the existing 152-byte block entry on this host.

Compared with the same local tree at `7dcbe625` before this change. A synthetic host probe preloaded 1,029,120 entries in
512 MiB, retired 137,216 via the real recycler and checked the remaining 891,904 plus every staged publication. One publisher
and one reader each requested 30 us of sleep between operations. Medians of eight alternating pairs: the longest table hold
fell from 113.76 to 0.53 ms, the longest publisher wait from 113.75 to 0.54 ms and the longest lookup wait from 113.75 to
0.49 ms. The full round took 191.34 vs 191.02 ms. With a fixed 1,400 publications and 1,400 reads, all six pairs finished
earlier (median 294.86 to 218.43 ms). These measure table contention, not displayed frames.

This trades some throughput under saturation for shorter stops. With two readers and a publisher running without sleeps
until the round ended (192,000 entries, 128 MiB, four pairs), the median round grew from 38.45 to 47.29 ms; the longest
publication wait fell from 22.29 to 1.54 ms, but one reader's p99 grew from 1.5 to 76 us. Shortening the backoff did not help
the tails. In eight alternating `jit_mt_compile.elf 8 4000 4` pairs with four compilers and 8 MiB, the maximum translation time
fell in every pair (medians 5.87 to 1.52 ms). Total table wait increased from 236 to 265 ms across threads. Elapsed time was
mixed (527 vs 531 ms). Both versions produced the same results. No post-change game comparison was made.

## Carry through a direct call and a proven return (2026-12-12)

In the baseline CoreMark profile the blocks at 0x402b6c and 0x402bdc after the calls to
`core_state_transition` accounted for 6.93% of cycle samples, including the caller's work.
Carry now follows one direct call in a promoted path. It can keep the callee prefix even when the
return is too far away. It follows a return only when the intervening IR proves X30 unchanged.
The existing chain-skip frame stays in place. A stop at either edge exits to the dispatcher.
The translation counts in separate verbose runs were two calls and two returns for the long call loop,
five and two for the nested benchmark, and no followed returns for either single-file zstd operation.

Compared with `ecdec88f` on the Ryzen 7 5800X3D, CPU 3. Medians from separate processes with
`perf stat` user counters, five runs per build for the call fixtures in ABBAABBAAB order and three
in ABBAAB order for the other workloads. The long loop ran the fixture's 60 million iterations on
each of two guest threads. The nested test used `jit_call_helpers.elf 10000000 single`.
zstd used the inputs and repetitions below. Wall times include startup. CoreMark ran 350,000
iterations per run and reports its own rate. The desktop was active and separate tests overlapped
some CoreMark runs. Code placement was not varied.

| Workload | User cycles, billions, before / after | Median before / after |
|---|---|---|
| Long call loop | 1.832 / 0.972 | 445.5 / 244.8 ms |
| Nested calls | 0.893 / 0.788 | 225.7 / 202.4 ms |
| zstd compress | 18.14 / 18.05 | 4.276 / 4.351 s |
| zstd decompress | 9.58 / 9.71 | 2.249 / 2.276 s |
| CoreMark | 66.27 / 65.72 | 21,937 / 22,732 iterations/s |

CoreMark's median branch misses fell from 161.5 to 67.0 million, but median cycles fell only 0.84%.
All six scores validated with CRC `0x382f`. Neither zstd timing improved. No Android game was measured.

The host publication test checks single- and multithreaded code with a caller, continuation and callee
on different pages, callback stops, nested depth, a replaced LR, RET X19 and invalidation. The guest
register-passing fixture checks the fault PC, address and LR inside a warmed callee. It passed under
QEMU, the interpreter and the JIT. The selected suite passed 85 tests after rebuilding an outdated
syscall trace fixture. The zstd regression and `make verify` (117 differential fixtures and 19 threaded
oracle runs) passed. Verification mode alone does not enable call following.

## Carry keeps intermediate writes across direct branches (2026-12-12)

A promoted path can now cross the old 32-instruction cut up to 64 guest instructions. The loop probe still stops
at 64. Explicit `BIFROST_JIT_BLOCK_LIMIT` values set the base limit for both tiers. The existing exit budget,
direct branch profile and IR density limits stay in force. No new entry type or patching rules.

The earlier non-loop experiments deferred all writes or preloaded pins. This one only defers a write when a later
one overwrites it and the intervening observers are exits or memory accesses. The use scan keeps the temporary
through the last observer, extending its life by at most four IR ops. The allocator may spill it. At a fault or
taken exit the saved op index selects the live writes and the saved layout gives each source's register or frame
slot. A clean register entry still agrees with memory. Self-loops retain their existing pin logic.

Compared with `c43486f1` on CPU 3 of the Ryzen 7 5800X3D. Five runs per build (ABBAABBAAB), medians,
`perf stat` user cycles and instructions. CoreMark ran 350,000 iterations each time. The zstd 1.6.0 CLI ran
level 3 with one thread and asynchronous I/O off. The input and repetition counts match the constant-offset
comparison below. Elapsed time includes starting the process for zstd. CoreMark reports its timed loop.

| Workload | Instructions, billions, before / after | Cycles, billions, before / after | Median before / after |
|---|---|---|---|
| zstd decompress | 35.43 / 33.81 | 11.00 / 9.52 | 2.571 / 2.235 s |
| zstd compress | 46.19 / 44.80 | 19.37 / 18.15 | 4.529 / 4.251 s |
| CoreMark | 208.60 / 205.45 | 68.15 / 65.61 | 22,509 / 23,034 iterations/s |

All ten CoreMark runs validated with CRC `0x382f`. The decode times separated (2.448–3.774 s before,
2.213–2.269 s after). Compression and CoreMark times overlapped.

The desktop was in use. One baseline decode took 3.774 s. The comparison includes it. The two builds
have different code placement, so the size of the gain may change with layout. The sum of emitted block
sizes in separate perf maps grew by 0.7% for one decode, 0.8% for one compression and 0.9% for a short
4,000-iteration CoreMark run. That includes replaced blocks and is not a resident memory measurement.

The new `jit_reg_pass` case overwrites w3 with a load after a conditional exit. Its code dump moves the
first write off the continuing path and into both the fault and branch exits. A throwaway build that omitted
recovery for just that function failed both checks. The real build, interpreter and QEMU passed. A temporary
set of 128 generated arithmetic, load and branch paths matched QEMU before and after a second thread started,
with Carry thresholds 0, 2 and 8. The focused suite passed 75 tests. `make verify` passed 117 differential
fixtures and 19 threaded oracle runs. Differential replay alone disables the new paths.

The zstd regression passed. With promotion after two entries, zstd compressed the archive byte-for-byte like a
native build of the same revision at levels 1, 3, 9 and 15 and decoded the native archives exactly. Host zstd
also decoded a four-worker guest compression. No Android game, other host CPU or persistent-cache speed test.

## Constant offsets in direct memory operands (2026-12-12)

The warmed zstd decode block at `0x470da8` used a separate `lea` for each of three stack loads and a stack store.
It now uses displacements on the accesses themselves. The generated block shrank from 737 to 719 bytes.
The page-check scratch is also unnecessary for covered stores and for covered loads into a pin or an XMM.
The loop pin picker still budgets for checked accesses. The guest state and fault recovery contracts are unchanged.

Compared with `0b8a8837` on a Ryzen 7 5800X3D, CPU 3, performance governor. Three runs per build in ABBAAB order,
medians of user instructions and cycles from perf stat. The guest zstd 1.6.0 ran single-threaded with asynchronous
I/O off. Input was `git archive 0b8a8837 Source Include Scripts Guest` (11,397,120 bytes), repeated as 48 files for
level 3 compression or 128 copies of a host level 3 archive for decompression. Each run used one process and
discarded output. CoreMark used 350,000 iterations.

| Workload | Instructions, billions, before / after | Cycles, billions, before / after |
|---|---|---|
| zstd compress | 47.53 / 46.19 | 18.31 / 18.55 |
| zstd decompress | 37.06 / 35.43 | 10.87 / 10.67 |
| CoreMark | 216.46 / 208.60 | 66.72 / 66.82 |

A second compression input included Docs (66,027,520 bytes, ten copies, BAABBA).
Instructions fell from 31.09 to 30.02 billion and cycles from 11.86 to 11.76 billion.
The instruction reduction repeated, but the cycle ranges overlapped on every workload.
CoreMark's median score fell from 22,616 to 21,956 iterations/s. All six runs validated with CRC `0x382f`.
The machine was in use and code placement wasn't varied. There is no established throughput gain.

Separate checks compared zstd output with the same revision compiled for x86-64 and decoded both inputs
with the host CLI. The zstd regression passed. The new displaced faults in `jit_host_fault` passed on the JIT,
the interpreter and QEMU. A temporary probe compared negative and positive offsets, width changes, a load
overwriting its base and tagged addresses across those engines and software guards. All 71 selected tests
passed, as did 117 differential fixtures and 19 threaded oracle runs. No game was measured.

## Read-only loop pins (2026-12-11)

The December 9 trial still counted temporaries after their results reached a pin. For pins past six the picker now
discounts a result when its pin can hold it through the last read. Only read-only registers qualify. Flag preparation
uses RAX, RCX and RDX. The multithreaded self-loop poll uses RAX, so the R11 scratch used to chain separate blocks
doesn't interfere. The fault loop in `jit_extra_pins` keeps x23 in R8 in the multithreaded code dump.

Compared with the allocator from `4b8010f3` in the same build, CoreMark's matrix loops at `0x401de0` and `0x401f84`
load x19, x20 and x21 once on entry. The bodies went from 16 and 21 host instructions to 13 and 18 without stack spills.
On `coremark.elf 0 0 0 350000` both runs validated with crcfinal 0x382f. Whole-process user instructions fell from
221.311 to 216.460 billion (2.19%). User cycles went from 65.923 to 65.671 billion in one pair, too little evidence
to claim a speedup.

`jit_extra_pins` passed 64 checks in the JIT, interpreter and QEMU, also with the JIT's extra pins, in-place updates,
RORX, Carry or chain skip disabled separately, immediate Carry, IR validation and software guards. A temporary probe
matched QEMU for 300 randomized integer loops before and after starting a second thread. `make verify` passed.
Differential replay disables pins, so the loop checks and code dumps matter here. The SDL/GL build passed 125 selected
tests covering the JIT, BusyBox and Toybox. Six focused headless checks passed after building the library separately
(`jit_mt_publication` timed out compiling it on the first run). No game or second host was measured.

## A reader could miss a retired block (2026-12-11)

A thread checked how far behind it was before reading the ring of retired addresses. While it was reading, another thread
could write enough entries to replace the oldest address. The reader then erased the wrong entry and marked the old address
as handled. A later check couldn't tell anything had gone wrong.

The test in `jit_mt_publication` saves the reader's position with 4,095 entries waiting, then writes two more before the
reader continues. The old code left the first block in the last-block cache, inline cache and indirect branch table. The
reader now checks again after reading and clears all three caches if it fell a full ring behind. It still keeps unrelated
entries when the writer stays within the ring.

The writer stores the address before it advances the counter. A second test stops it between those two steps. At that
point the counter is exactly 4,096 ahead and the first address is already gone. Changing the check to allow that gap
made this test fail. Both frame layouts passed with the fix. No game failure has been traced to this race.

## Letting other threads publish during recycling (2026-12-11)

Arknights on a Ryzen 5 9600X, one traced cache fill per build. The baseline was 1ec5cfbb. Both runs used the SDL and GL
release build with temporary timers around recycling, guest futex calls and blocking host locks, plus frame tracing and
perf scheduler events. The frame interval is between swaps on Unity's surface. These runs measured loading, not battle FPS.

| At the first rebuild | Before | After |
|---|---:|---:|
| Live blocks | 983,505 | 981,215 |
| Time walking blocks | 92.58 ms | 44.22 ms |
| Time scanning edges | 16.13 ms | skipped |
| Rebuild under the table lock | 112.91 ms | 47.02 ms |
| Longest blocking write wait that began during retirement | 174.83 ms | 0.94 ms |
| Frame interval containing the rebuild | 203.52 ms | 132.70 ms |

The recycler took the lock back before sleeping writers woke. All six observed writers that blocked during retirement
were still waiting when the rebuild started. With a short break for queued writers, all 51 recorded waits ended before
the rebuild. The table still stays locked during the rebuild itself. Unity's main thread waited 47 ms there.

Walking four shards together lets the CPU fetch independent map nodes. The first rebuild used to scan about 1.6 million
edges and keep them all because the batch had yet to drain. Later rebuilds still remove edges from completed drains.

In an intermediate run an audio thread waited 211 ms to start a second round. A successful lease during retirement
no longer requests another round. If the compile lock is busy, the request stays pending for a later translation.
Only one round ran in the final trace. The code index cleanup and edge sweep continued after the rebuild.

## Removing an incoming edge in constant time (2026-12-11)

The shared JIT prepends edges to each target's list. Retiring the oldest sources first used to search from the head once per
edge, under the exclusive table lock. Each published edge now points back to the pointer that leads to it. The next link shares
space with the target pointer used before publication. `MtEdge` stayed at 72 bytes on x86-64. The chunk still owns a retired
edge until all threads have left its code. `jit_mt_publication` checks the links after removing sources out of order.

On a Ryzen 5 9600X, a static AArch64 guest created and joined a thread to switch on MT publication, then called 16,384
consecutive single-instruction branches in address order. Branch i went to return instruction i modulo the target count in a
second 64 KiB range. Only the first range was unmapped. Median guest elapsed time for that `munmap` in milliseconds across nine
runs per build, alternating which build ran first, with the SDL and GL release build of 4974473a as the baseline.

| Targets | Before | After |
|---:|---:|---:|
| 1 | 235.665 | 1.334 |
| 16 | 53.390 | 1.381 |
| 256 | 4.812 | 1.413 |
| 4,096 | 1.490 | 1.371 |
| 16,384 | 1.804 | 1.728 |

The sparse runs overlap. This measures source retirement on a synthetic workload. Game frame times and the separate
side-table rebuild were not measured here.

## Bit-field extracts with rorx; a seventh loop pin did not pay (2026-12-09)

Question: CoreMark's matrix kernel runs at IPC 4.7, so each host instruction in its loops costs cycles. The two hot scalar loops (guest `0x401f84`,
the bit-extract tail, and `0x401de0`, the multiply loop) against the guest code and a gcc 16.2 `-O3` x86-64 build of the same source (built in a
temp directory; different compiler, so counts are indicative). Instructions per pass:

| Loop | Guest | Native `-O3` | JIT |
|---|---|---|---|
| `0x401f84` | 11 | 16 | 23 |
| `0x401de0` | 8 | 10 | 16 |

The JIT's extras per pass: three reloads of the invariants x19, x20 and x21 from the CPU struct (nine candidates for six pins), two `lea` that form
window base + guest base + scaled index (no x86 address holds all three), and one or two register copies (`ubfx` writes a copy of its source, `madd`
is three-operand). The two loops are 57% of the kernel's instructions (63.8k and 58.9k of 216.3k per iteration); entry and exit work is 7% and 10% of
their blocks, so the bodies dominate. They are single-block self-loops, so cross-block register work does not reach them.

Seventh pin, tried and reverted: R9 added to `PIN_REGS` (the December 11 entry revisits R8 and R11). Host
instructions per iteration 638,725 to 638,076 (-0.10%). `BIFROST_CODE_DUMP` shows both hot loops still at six pins with the three reloads: the
picker declines a seventh pin where it would leave too few temporaries, so only a few other loops took it.

`rorx`: a zero-extending field above bit 0 (`ubfx`) whose source is still needed was `mov d,s; shr d,lsb; and d,mask`; with BMI2 it is
`rorx d,s,lsb; and d,mask`, gated on `CpuFeatures` and off with `BIFROST_NO_RORX=1`. Instructions 638,725 to 633,039 per iteration (-0.89%,
deterministic; the loop-`0x401f84` body is 21 instead of 23). Cycles, 12 code placements (a throwaway `TMPPAD` of int3 bytes before every block, 0 to
61 bytes), two runs each, alternating, `perf stat` on one core, CoreMark 120,000 iterations: median -0.82%, mean -0.82% +/- 0.88 (sd), fewer cycles in
9 of 12 (placements from -2.4% to +0.6%; the same config run twice differs by a median 0.52%, at most 2.04%). All 48 runs kept the CRC.

Address forms, measured on the same host (L1-resident pointer chase, cycles per dependent load): `[rax]` 4.01, `[r10+rax]` 4.01, `[rax+8]` 4.00,
`[r10+rax+8]` 5.01, `lea rax,[rax+8]; [r10+rax]` 5.01. Indexed addressing is free; a base + index + displacement load costs one cycle more, so
folding a constant offset into the address saves the instruction (3.2% of CoreMark's executed ops are such `lea`s) and no latency.

Checked: `jit_bfm_extract` (3,102,720 checks) in the JIT, under `BIFROST_JIT_VERIFY` and with `BIFROST_NO_RORX=1`, and it runs 315k fewer
instructions with `rorx` on; on an emulated Haswell (`test_host_cpu_models.sh` and the same test, QEMU decodes the hand-assembled VEX bytes);
`verify_jit.sh` 117 differential fixtures and 19 threaded oracle runs; the JIT-filtered `run_tests.sh --strict` 108 of 109 (`jit_mt_publication`
timed out in the run that rebuilt the host library and passed alone in 3 s); unit, toybox and real-world 303 of 305 with 2 skipped
(`fork_stuck_report` greps the process name and passed under a `bifrost-emu` link; `test_fork_lock_contention` timed out, left alone). Not run: a game;
a host without BMI2 (`BIFROST_NO_RORX=1` takes the same code path, and `Haswell,-bmi2` was not tried: the host libraries are built for BMI2); Intel and Zen 5.

## Loops pin six registers when nothing in them calls out (2026-12-08)

`PIN_REGS` is R12-R15 and then RSI and RDI. The extra two are taken only when `loop_allows_extra_pins` admits every op of the
loop (plain integer ops, and loads and stores that `compile_guarded_mem` takes) and the picker's estimate still fits every
temporary. `BIFROST_NO_EXTRA_PINS=1` gives the old four, so every comparison below is one binary against itself.

CoreMark `0 0 0 200000` (crc 0x4983), Ryzen 7 5800X3D, core 3:

- Instructions -1.66% (14 of 14 pairs). Both matrix loops (`0x401de0`, `0x401f84`) take six.
- Cycles at the build's own code placement: mean +0.00% +/- 0.84. Over 12 placements (int3 padding before each block, a
  throwaway build): median -1.40%, mean -1.50% +/- 1.28, fewer in 10 of 12.

ART bootstrap, 20 pairs: instructions -0.19%, cycles -0.46% (mean -0.38% +/- 0.41). Of 900 loop translations there, 365 had more
than four candidate registers, 358 of them qualified and 329 took five or six. The six `bench_*` programs: instructions within
0.02%, cycles within noise.

Checked: `jit_extra_pins` (62 checks, also under `BIFROST_NO_EXTRA_PINS`, `CARRY=0`, `CARRY_AFTER=0`, `NO_CHAIN_SKIP`,
`NO_PIN_INPLACE`, `IR_VALIDATE`, software guards, `--no-jit` and QEMU); it fails 2 checks on a build that skips storing RSI/RDI
at a memory fault exit. A throwaway fuzzer of random single-block loops against QEMU (30,000 loop runs, half with a second
thread; in one seed 121 of 250 loops took five or six pins). `make verify`, 141 unit, 19 window-free integration and dynamic and
65 toybox and real-world tests, ART bootstrap 25 times. Not run: a game, an Intel or Zen 5 host. FP, SIMD, atomics and calls
keep a loop at four.

## Region planning: what Solar Smash's block edges cost (2026-12-08)

Analysis for the region plan in the guide; nothing was built. Data: the 2026-12-02 trace and IBS samples of one Solar Smash run
(a build from before twelve registers), re-read with a copy of that day's script that splits samples by what the instruction
touches. "Integer registers" means loads and stores of `cpu.regs`/`sp`. Share of the game process's samples:

| Cycle samples | Entry | Exit | Cold | Body |
|---|---|---|---|---|
| All | 12.3% | 5.9% | 3.3% | 64.8% |
| Integer registers | 7.8% | under 0.3% | under 0.3% | 5.7% |
| Vector registers | 0.5% | 0.5% | under 0.3% | 0.7% |
| Jumps, calls, returns | under 0.3% | 1.7% | 2.1% | 9.2% |
| Other CPU struct, pc, flags | 0.4% | 1.4% | under 0.3% | 6.2% |

In sampled instructions (not cycles) entry is 3.4% and its integer register loads 0.7%, so most of the 7.8% is likely the stall of
arriving at a block, charged to its first loads. That is an inference, not a measurement. Vector state is small in this run.

The same day's model, cycles saved with 99% of block entries covered (114,084 blocks; 90% is 19,659):

| Edges joined | Keeping 10 registers | At 90% of entries |
|---|---|---|
| Direct branches | 4.4% | 2.7% |
| and returns paired with their call | 6.4% | 4.2% |
| and an indirect branch's usual target | 10.7% | 6.9% |

Keeping 6 registers gave 10.2% and keeping all 31 gave 12.1% on the last row. The model removes all of a joined edge's entry and
exit samples whatever the register count, and those include register loads, so the small spread does not show that the gain needs
no registers. 39.7% of entries end in an indirect branch; for 47.1% of those one target takes 90% or more.

What shapes the plan:

- Paths first: among each profile's 200 hottest blocks, multi-block loops held 1.4% (SpongeBob loading, 2026-11-24) and
  3.8% to 5.2% (Solar Smash, 2026-11-28) of all JIT samples; those 200 blocks were under 40% of the samples.
- No new profiling on entries: Tier-2 was removed partly for its cost. Next-executing-tail selection counts only likely path
  starts and then takes the path that runs next, which an emulator can record by interpreting
  ([Duesterwald and Bala, ASPLOS 2000](https://prolangs.cs.vt.edu/refs/docs/Duesterwald-asplos00.pdf)).
- Calls and returns: leaf inlining was measured as a loss on 2026-08-15 (the callee's FP registers contended with the caller's
  in the ten-register pool), so step 2 has to watch for that.
- Longer blocks already measured on kernels (2026-12-05, `BIFROST_JIT_BLOCK_LIMIT=128` against 32 over 12 code placements:
  collide -18.6% time, skinning -17.7%, audio mix -12.4%, CoreMark flat). Not measured in a game.
- Not adding pins or deferred stores: both were tried for non-loop blocks and lost (2026-11-24). (Soft pins, removed on
  2026-11-29 over a Solar Smash crash, were never shown to cause it: the crash came back without them.)

Registers, from the same trace (8.0 million block entries sampled, integer registers a run of consecutive executed blocks
reads or writes; touching is an upper bound on what must be held at once):

| Blocks in a row | Guest instructions (median) | Registers touched (median) | 7 or fewer | 9 or fewer | More than 12 |
|---|---|---|---|---|---|
| 1 | 8 | 6 | 63.2% | 77.3% | 12.2% |
| 2 | 19 | 10 | 34.4% | 48.3% | 29.1% |
| 4 | 39 | 14 | 12.9% | 22.5% | 59.4% |
| 8 | 79 | 17 | 5.5% | 9.5% | 79.3% |

A guarded Android access takes up to three scratch registers (`compile_guarded_mem`: `effective`, `temp`, `page`), which leaves
roughly seven of ten, or nine of twelve, for guest values. Only 5.6% of entries are into blocks of 32 or more instructions
(median block 8), so raising the block limit can remove few edges in this game.

Judgment, not measurement: for this game's CPU cycles, expect under 1% from longer blocks, about 2% to 4% with calls and
returns, and about 4% to 7% with indirect targets too, against the model's 10.7%. Frame rate may not move at all (on 2026-11-28
a change that removed 14% of the instructions in one scene gave 2% more frames).

Not known: how much a path compiler captures of the model's edges (paths copy join points and stop at limits), the code-cache
growth from copied paths (the cache was 92% full after two minutes of this game on 2026-11-28), and translation time.

## Twelve allocatable registers: RSI and RDI (2026-12-08)

`ALLOC_REGS` grew from ten registers to twelve. RSI and RDI come last, so the allocator reaches them only when the other
ten are taken. They are caller-saved: the sites that listed RAX, RCX, RDX, R8, R9 and R11 by hand now use
`ALLOC_CALLER_SAVED_MASK`, and the slow paths of `emit_load_mem`/`emit_store_mem` move the address to RDX before they
load RDI and RSI. They are not loop pins and not register-passing hosts.

Checked twice, with RSI and RDI first in the order (so almost every block uses them) and with the final order: `make
verify`; 140 unit tests matching the JIT, SIMD, FP, atomics, thread and exec names; 19 integration and dynamic tests
without windows; 65 toybox and real-world tests; `sequence_fuzz.py` seeds 1, 7 and 11 (4,800 sequences each); the window-free
ART bootstrap 15 times; CoreMark under `BIFROST_JIT_VERIFY`. All passed apart from two things HEAD does too: the `fcvtzu`
case in the roadmap (seed 1), and one logged `PC DIVERGENCE` in CoreMark's block at `0x407eac`, not traced.
`jit_emitter_slow_paths` now uses RSI and RDI as address, source and destination and checks the address the load helper
gets; with the ordering undone it fails 448 cases, all with the address in RSI or RDI. The test guide says guest code does
not reach these slow paths today (not rechecked), so the ordering protects a path nothing currently takes.

Speed, against a clean build of `75079b3c`, Ryzen 7 5800X3D, `performance` governor, alternating pairs, user-mode counters:

- Instructions: CoreMark +0.02%, six `bench_*` programs -0.05% to +0.04%, ART bootstrap inside run-to-run noise.
- CoreMark cycles, 23 pairs: median +0.21% (95% bootstrap -0.49% to +0.44%). No difference.
- ART bootstrap cycles, 55 pairs: median +0.20% (-0.03% to +0.79%), mean +0.56%. No gain; a cost of about half a percent
  is neither shown nor ruled out.

Evictions made because every register was taken, counted as they ran (a throwaway counter in temporary copies):

| Workload | Reloaded later, 10 registers | 12 registers |
|---|---|---|
| CoreMark (20,000 iterations) | 8 | 0 |
| `bench_*` | 0 to 56 | 0 to 27 |
| ART bootstrap | 879,304 | 257,578 |

So twelve registers remove most of the shortage in ART's code, but there was little of it: the saving is about 1.2 million
loads and stores in a run of 6.7 billion instructions. CoreMark fills the pool often (5.7 million times) with values that are never
read again.

A game is different. The maintainer played Solar Smash once on each counting build the same day (one counter file shared by
every process of the session, `perf stat` instructions over the whole session). A counted event is six host instructions, which
are taken out of the shares below; the counters were 14.9% of all instructions with ten registers and 1.8% with twelve.

| Solar Smash | 10 registers, 86 s | 12 registers, 76 s |
|---|---|---|
| Pool full | 7.12 billion | 1.23 billion |
| Pushed out and reloaded later | 2.92 billion | 0.28 billion |
| Those reloads, share of instructions | 0.69% | 0.049% |
| With the stores | 1.24% | 0.089% |

So the game runs short far more often than ART or CoreMark do, and two more registers remove more than nine tenths of it,
about 0.6 to 1.2% of its instructions (some of the stores are write-backs the block exit would make anyway). One run each with
different play, and the counters slowed the ten-register build more, so rates per second are not comparable. Neither session
logged a fatal error. The game's cycles and frame times were not measured.

The 2026-11-28 Solar Smash row "in code with spills or reloads 15.2%" is not a measure of this shortage. The flag marks a
whole operation whose code has any register load, store or eviction, vector registers included (`compile_ir_inst`). That row
did not show on its own that the game's integer allocator runs short; the counts above do.

Not measured: a game's cycles or frame times, an Intel or Zen 5 host, `test_fork_lock_contention`.

## Register shifts on bytes and halfwords are native (2026-12-05)

`SQSHL`, `SRSHL`, `SQRSHL` and their unsigned forms on `.8b`, `.16b`, `.4h` and `.8h` called the C++ helper
`run<SatRoundShift>`; only `SRSHL`/`URSHL` on `.2s`/`.4s` were inline. A decoder run (below) counted 128,699,224 calls of
`SRSHL .8h` and 776 of `UQSHL .8h`, and nothing else (a throwaway counter in a copy of the helper, outside the repo); every
call had the same count in all eight lanes. `perf` put the helper at 25.0% of the decoder process's samples.

Now `NativeSIMDInline.cpp` widens eight lanes to dwords in YMM0-2 (`vpmovsx`/`vpmovzx`), shifts left with `vpsllvd`
and right with `vpsravd`, rounds with `(y + 1) >> 1` for `y = n >> ~b` (zero for a positive count), clamps for the
saturating forms with `vpmin`/`vpmax` and sets QC from a `vptest` of what was clamped, then narrows with a pack and
runs `vzeroupper`. `.16b` makes two passes and borrows XMM3, so `native_simd_cache_compatible` refuses it (a boundary
for the vector cache, as the helper was). `emit_vex3` gained an `l256` argument. Needs AVX2; hosts without it keep the helper.

Android's `c2.android.avc.decoder` on a 60-frame 1080p H.264 test clip, HEAD's build against the change, 5800X3D, three
alternating rounds of eight passes, first pass left out:

- time per pass: 1.76-1.85 s before, 0.69-0.77 s after.
- CPU time of the whole run (including starting the runtime): 43.5-43.8 s before, 24.3-24.7 s after.
- `perf` samples in the decoder process for eight passes: 55,601 before, 26,437 after, with no helper left in the profile.

That is more than the helper's own 25%: the call also writes every cached vector back and the result returns through
memory. The split between those costs was not measured. The guide used to say that a helper call stops a block from
caching vectors; it is a boundary (`vec_cache_may_enable`), and the guide now says so.

Checked against `qemu-aarch64`: the 60 decoded frames' CRCs equal the host ffmpeg's; a throwaway program of 392 cases
(every form, exhaustive operands for byte and halfword lanes at all 256 counts, random operands, FPSR.QC, low and high
registers, every aliasing pattern; 41.4 million executions) matched in the old JIT, the new JIT, with
`BIFROST_NO_VEC_CACHE=1` and with `BIFROST_NO_AVX2=1`; `sequence_fuzz.py` with an extra pool of these words (seeds 1
and 2, 9,600 sequences) found no mismatch. `jit_native_simd_gen` covers all 42 vector forms. `make verify`,
`run_tests.sh --strict` with `--filter jit` (65) and `simd|neon` (45), `make generated-check` and `ManagedServiceBatch`
with the JIT (855 checks) passed.

Not measured: any app or game, NewPipe playing 1080p on screen, an Intel or Zen 5 host. Left on the helper: the saturating
word forms, 64-bit lanes and the scalar forms (none ran in the decoder).

## Integer vector extracts, selects, widening math and multiply-add work in place (2026-12-05)

The inline bodies in `NativeSIMDInline.cpp` copied each cached operand into
XMM0-2, worked there with two-operand SSE and copied the result back. `EXT`,
`BSL`/`BIT`/`BIF`, `SSHLL`/`USHLL`/`SHLL` (so `SXTL`/`UXTL`), the widening
add, subtract, multiply and multiply-accumulate forms, and 16- and 32-bit lane
`MLA`/`MLS`/`MUL` now name the cached registers in VEX forms when every operand
is held (`vpalignr`, `vpmovsx`/`vpmovzx`, `vpxor`/`vpand`). Byte-lane multiplies
and the uncached paths are unchanged. No new CPU gate: the cache needs FMA3.

Nine-kernel set (the 2026-12-03 sources, clang, static), HEAD's build against the
change, 5800X3D, one pinned core, per-frame user counts from the difference of a
long and a short run, median of 5 alternating runs, one code placement:

- audio mixer: instructions -11.0%, cycles -5.3% (run spread 2.7%).
- collision: instructions -13.7%, cycles -7.9% (spread 7.2%).
- skinning: instructions -9.9%, cycles -0.1%: the copies removed there were free.
- hash, VM, particles, culling, animation, matrices: instructions unchanged,
  cycles within 0.8%.

Checksums equal `qemu-aarch64`'s. A throwaway differential of 2232 cases (every
changed form, offsets and shifts, low and high registers, every aliasing pattern)
matched `qemu-aarch64` in the old JIT, the new one, the interpreter, with
`BIFROST_CARRY=0`, `BIFROST_CARRY_AFTER=0` and `BIFROST_NO_VEC_CACHE`; its
register-to-register vector copies in translated code went from 7058 to 483.
`make verify`, `run_tests.sh --strict` with `--filter jit` (65) and `simd|neon`
(45) and `ManagedServiceBatch` with the JIT (855 checks) passed.

Not measured: any game, other code placements, an Intel or Zen 5 host, CoreMark.

## Scalar float math and immediate shifts read their operands in place (2026-12-05)

Scalar FP operations copied each cached operand into XMM0/XMM1 with `movaps`
before a two-operand SSE instruction. `FP_BINOP` (min/max and by-element
included), `FCMP`, `FSQRT`, `FABS`, `FNEG`, `FCVT` and `FRINT` (not FRINTA) now
read the pins and use the VEX.LIG three-operand forms (`emit_fp_scalar`). The
bits above a VEX scalar result come from the first source (the instruction
reference's `DEST[127:32] := SRC1[127:32]`), an input the operation already
waits for, so no false dependency appears. The JIT already requires FMA3, and a
block only caches registers with it, so there is no new CPU gate.

Immediate vector shifts outside the cache took the register apart: two 64-bit
loads, `vinserti128`, a 256-bit shift, `vextracti128` and two stores on AVX2
hosts, or two 64-bit SSE halves. Cached and uncached shifts now share one
128-bit path through `load_vec`/`store_vec`, and a cached plain shift is
`vpsll`/`vpsrl`/`vpsra` straight into the destination's pin. An orphaned copy of
the old shift notes in `SIMD/Memory.cpp` is gone.

Measured on the nine-kernel set of the 2026-12-03 analysis (clang
`-O3 -ffp-contract=off`, static, headless builds of d8d08d9e and the change,
pinned to one core of a Ryzen 7 5800X3D, minimum of repeated alternating runs):

- 7 runs each: cull -16.0%, matmul -12.3%, particles -5.0%, the other six within 0.9%.
  Whole run `instructions:u` -5.2%, `cycles:u` -5.0% (one `perf stat` each).
- Across 12 code placements (a throwaway padding knob in both builds, 3 runs
  each), median changes: cull -14.7% (-15.4 to -11.0), matmul -12.7% (-15.2 to
  -10.9), particles -3.5% (-5.4 to -2.8), the other six within 0.5%. One
  checksum per kernel everywhere, equal to `qemu-aarch64`'s.

Checked: a throwaway differential of 791 cases (every changed scalar operation
and every compare condition through branch, select and `mrs`, aliased operands,
more registers than the cache pins, every shift-by-immediate op, width and Q on
special and random values) matched `qemu-aarch64` with the interpreter, the old
JIT and the new one, also with `BIFROST_NO_VEC_CACHE`, without both caches and
with `BIFROST_CARRY=0`. Its translated code went from 1,257 `movaps` to 17.
`make verify` (116 fixtures, 18 threaded oracle runs), `run_tests.sh --strict`
with `--filter jit`, `simd`, `fp` and `fcvt` (65, 34, 17 and 7 tests), and
`ManagedServiceBatch` with the JIT passed.

Not measured: any game, an Intel or Zen 5 host, CoreMark. Integer vector
operations that copy before a two-operand instruction were unchanged here; the
section above covers part of them.

## The `zstd` store-forwarding lead was a false reading (2026-12-04)

`ls_bad_status2.stli_other` does not count failed forwards. Native probes on the
5800X3D: a failed forward in a dependent chain (4-byte store, 8-byte load) costs
about 18 cycles (19.1 against 1.1 an iteration) and counts 1 to 4 events; an
8-byte load at +8 inside a 16-byte store forwards and still counts 1; a 4 KiB
alias counted 0.27 in one loop at no visible cost and 0 in another; reloading an
address from memory before a load that misses counted 0.08 with nothing to
forward. perf shows the same IBS record for a failing and a forwarding load.
Samples of the counter land on the instruction after a failing load.

A throwaway ptrace tracer (Capstone, taking read or write from the mnemonic
because its access flags call several vector stores reads) single-stepped 80
windows of 20,000 instructions of `zstd --single-thread` and checked each load
against the last 64 stores; it classified the probe shapes correctly. In
translated code, 342,173 loads at -1 and 342,745 at -3: none partially
overlapped a store and none read inside a wider one. It did find 2 and 85
partial overlaps among about 24,500 loads of the emulator's own C++ per run, and
6 among 251,769 in the host's zstd 1.5.7 at -1. Had the 1.46 events per 100
instructions at -1 been failed forwards, thousands would show. The hottest
samples sit on guest memory loads with no related store. What fires the counter
there, and whether it costs anything, is not established. Not covered: stores
more than 64 back, one page at two addresses, other programs; about 1.5 M of
14,560 M instructions were traced at -1.

The gap to native `zstd` is mostly more instructions: 2.69 times as many at -1
(IPC 3.34 against 3.16) and 2.78 times at -3 (2.50 against 2.01). Executed host
instructions in translated code, from the same traces:

| Kind | -1 | -3 |
|---|---|---|
| Guest register loads and stores | 27.4% | 21.3% |
| Arithmetic and vector work | 16.3% | 19.7% |
| Register moves, extensions, constants | 13.9% | 13.8% |
| `lea` | 10.8% | 10.9% |
| The program's own loads and stores | 10.2% | 10.0% |
| Guest flags | 5.7% | 6.0% |
| Branches and jumps | 5.7% | 5.7% |
| Compares and tests | 4.0% | 4.1% |
| Spill slots | 3.4% | 4.4% |
| Push, pop, other CPU fields, rest | 2.5% | 4.3% |

## Integer programs, and a store-forwarding lead (2026-12-04)

Measured on the build with the `umov` fix below, Ryzen 7 5800X3D, pinned to core 3,
desktop in use (browser open). Guests: `Tests/Apps/zstd-aarch64` 1.6.0
(`--single-thread`), the toybox fixture, `coremark.elf`. Input: generated
lowercase words separated by spaces, no newlines (so `sort` measured nothing).

QEMU cycles over ours, best of three, start-up included: zstd -1 2.47, -3 1.74,
-12 1.78, -d 2.88, sha256sum
2.66, sha1sum 1.53, md5sum 1.94, wc 2.15, grep 2.67, a toybox shell loop 3.67,
CoreMark 2.91.

Marginal cost per guest instruction (4 MiB input minus 1 MiB; guest counts from
`--no-jit -v`, host counts best of five):

| Program | Guest instr/byte | Host instr/guest | Cycles/guest |
|---|---|---|---|
| md5sum | 43.0 | 2.51 | 0.51 |
| sha1sum | 66.8 | 2.71 | 0.62 |
| wc | 20.8 | 2.83 | 0.68 |
| zstd -1 | 38.3 | 2.87 | 0.85 |
| sha256sum | 126.4 | 2.96 | 0.73 |
| grep -c | 17.2 | 3.24 | 0.85 |
| zstd -d | 13.0 | 3.26 | 0.97 |
| zstd -3 | 42.7 | 3.29 | 1.36 |

Against the host's zstd 1.5.7 on a 128 MiB input (not the guest's version): at -1
4.36 G cycles against 1.71 G, at -3 7.53 G against 3.36 G.
`ls_bad_status2.stli_other`: 212 M against 45 M at -1, 330 M against 88 M at -3,
97.8% of the -1 samples in generated code. This was read as failed store
forwarding, which it is not: see the section above.

## A register copied after `umov` followed its source (2026-12-04)

Found while profiling integer programs: the static AArch64 `zstd` 1.6.0 in
`Tests/Apps` segfaulted compressing a 16 MB text at level 12 (512 KB was
enough); QEMU compressed it. It needed Carry's exit follow, and a flip limit in
a throwaway build put it on the eighth flip, block `0x42c664` of the row match
finder. Its IR tested a constant for `cbz x8`: after `umov` wrote x5 directly,
`mov x8, x5` recorded x8 as x5's own vreg, and the later `mov w5, #0x3f` left
that entry in place and marked the vreg constant. Carry only put the three in
one block. A direct guest probe fails without Carry and passes with
`BIFROST_NO_FWD=1`. `STORE_REG` now drops what was forwarded from the stored
register's own vreg. `umov` and `smov` are the two ops the translator hands a
guest destination; all four `smov` forms in the test went to the interpreter
(`BIFROST_FALLBACK_PROFILE`), though the IR has a native op for them.

Checked: `jit_fwd_direct_write` (61 checks, same on QEMU) failed 9 on the build
before; `zstd --single-thread` -12 and -19 output is byte-identical to QEMU's.
Translation cost: the ART JNI bootstrap runs 0.30% more instructions (6.928 to
6.949 G, means of six alternating runs); scanning on every store, without the
`own_vregs` mask, cost 0.61%.

## `jit_mt_publication`'s signal-return miss was the preemption ticker (2026-12-04)

The multithreaded signal-return check expected the handler's `ret` to chain
through the signal trampoline on every repeat after the first. An MT
indirect-branch probe misses when the epoch has moved since the dispatcher's
grant, and the ticker moves it every millisecond, so a tick landing in that
window leaves at the trampoline. That is preemption working: the next dispatch
finishes with the expected state. The test now retries such a miss (MT only,
only when the epoch moved) and still requires two chained returns. No emulator
code changed.

Checked with a temporary harness repeating the check: 3 misses in 20,000 runs,
all with the epoch moved during that dispatch; with a thread advancing the epoch
without pause, 198 of 200 runs missed. The fixed check ran 30,000 times in each
of MT and ST with no failure.

## Tagged addresses: Android refused again, memory calls untag (2026-12-04)

`fa35da7d` accepted `PR_SET_TAGGED_ADDR_CTRL` in every guest. In Android
processes Bionic's startup then tagged every heap pointer `0xb4` (a probe
against the pinned runtime: `malloc(32)` untagged on the build before,
`0xb400...` after), and `mprotect` on a heap page failed with ENOMEM because
the memory-management calls used the tagged value. `munmap` and `madvise`
returned success and did nothing. Android refuses both prctls again; the five
calls untag as `mm/` does. Disabling the ABI no longer turns data TBI off, a
Linux `execve` clears both, and PR_GET rejects nonzero arguments. Private
futex keys keep the tag: `get_futex_key` uses the address as passed.
qemu-aarch64 11.1.3 differs there and in ignoring a tagged
`MADV_DONTNEED`, so the kernel sources were the reference for both.

The persistent cache's fingerprint holds `data_tbi()` and is computed once per
instance, so an instance kept across a change (no fresh JIT available) could
have reloaded records of the other setting; `disk_cache_ready` now stops using
it. Found by reading the code, not reproduced.

Checked: a 62-call tagged-pointer sweep built static with glibc and with NDK
r30 Bionic (all pass on both engines); NDK CoreMark `-O2` and `-O3` validate
(about 15,200 and 15,600 iterations/s, one run each, nothing to compare with);
`make verify`; `test_android_bionic.sh`; 98 of 100 selected JIT tests and 29 of
29 selected interpreter tests. The two JIT failures were
`test_fork_lock_contention` (known) and `jit_mt_publication`, killed at its
limit while rebuilding the headless library. Looping that test's binary gave
no hang, and 2 failures in about 2,400 runs: with multithreading on, the
second warmed signal return stopped at the trampoline instead of chaining, and
the next dispatch finished with the expected state. Not run: games, Android
apps, graphics or Binder paths with tagged pointers, a real arm64 kernel.

## Shuffles, element inserts and single vector accesses stay native (2026-12-03, finished 2026-12-04)

Two causes found in game-style kernels. ZIP/UZP/TRN and INS (element) were
vector cache boundaries: the memory path built its `pshufb` masks from
immediates every time, and an insert was a GPR read-modify-write of `cpu.v`.
Single-lane LD1/ST1 went through the software guard (`emit_memory_guard`,
about 22 host instructions a lane), and a single Q load or store never took
the unguarded mode. Now both shuffles and inserts work between the pinned XMMs,
and the lane forms share the guarded 16-byte emitter (`compile_guarded_vector`).

Measured on 2026-12-03 per frame against HEAD `2a362770`: collide -55.7%
cycles (-52.6% host instructions), skinning -45.5% (-50.4%), anim -12.6%
(-17.2%). The first build put the 16-byte check's two scratch values in one
register; `jit_guard_stubs` and `jit_window_bounds` caught it.

That run also reported culling about 14% slower with an unchanged instruction
count. On 2026-12-04 it did not reproduce. The hot block (58 guest, 2,928 host
instructions) is byte for byte the same in both builds, apart from addresses.
The two binaries saved that day gave 366.2M and 362.8M cycles over 2,000
frames (medians of 7). Per frame, taken as the difference of 9,000 and 3,000
frame runs, four builds with and without the change lay between 102.7k and
106.9k cycles, and one binary varied by up to 4% between rounds. Padding every
block to move placement spread medians by 2.4%. The method of that day took the
difference of 300 and 900 frame runs, each carrying about 156M cycles of start-up
whose swing (4.9M over 12 runs) is some 8% of the difference. The 117k-119k
values themselves did not recur and are not explained.

Finished on 2026-12-04: `jit_neon_struct` faults every single-lane size and
`ldr q`/`str q` at a page edge, onto missing and read-only pages, with a dirty
cached vector, and checks the replayed instruction. It passes on QEMU, the JIT,
the JIT with software guards and the interpreter; a build with the lane index
flipped fails 39 of its checks. `sequence_fuzz.py` with its pool biased to
ZIP/UZP/TRN and INS ran 12,000 sequences of up to 24 instructions with no
mismatch against QEMU. The Tracy build compiles and runs; its new zone names
were not viewed, as no capture tool was at hand.

Not measured: games, and these page edges under Android pointer tags.

## Common NEON forms out of the interpreter (2026-12-04)

A sweep ran one representative of 8,334 data-processing and FP/SIMD instruction
forms, taken from 1,344 guest libraries (a form needed 20 uses in at least two),
in a three-instruction loop under `BIFROST_FALLBACK_PROFILE`. 96 plain ARMv8.0
FP/SIMD forms ran in the interpreter (92,926 static uses of 14.4 million FP/SIMD
words). One such instruction in a nine-instruction loop took it from 1.2 ns to
41-91 ns a pass, and a loop of three `sqadd.4s`, demoted to `interp_only`, ran
at 307 ns where QEMU took about 20.

Now native, as `native_simd.txt` kinds: SQADD/UQADD/SQSUB/UQSUB (32 and 64-bit
vector, all scalar), SQSHL/SRSHL/SQRSHL and the U forms by register, scalar SSHL
and USHL Dd, SQDMULH/SQRDMULH (vector, scalar, by element),
SQDMULL/SQDMLAL/SQDMLSL, SUQADD/USQADD/SQABS/SQNEG, SQSHL/UQSHL/SQSHLU by
immediate, ADDP Dd, the scalar FP pairwise ops, FMAXV/FMINV/FMAXNMV/FMINNMV,
vector SCVTF/UCVTF/FCVTZS/FCVTZU with fraction bits, and UCVTF/FCVTZU .2d.
Inline: SatAddSub .2s/.4s, SatMulHigh vector, SRSHL/URSHL .2s/.4s (AVX2),
FADDP, ADDP Dd and the .2s/.4s fixed-point conversions. Scalar
FCVTNU/PU/MU/AU no longer fall back either. Every row was checked before it was
added: each word it accepts fell back before and runs under QEMU, so no row
displaces a `simd_dp.txt` lowering or accepts an unallocated encoding.

After: 22 baseline forms still fall back (8,695 static uses): TBL with three or
four registers and TBX (6), FCVT between half and single or double (3), vector
CLZ (5) and 8 others (64-bit shifts by immediate such as `sshr .2d, #63`,
scalar `sshr`/`sli` Dd, scalar compares, `facgt`). AES and SHA also still fall
back; `AT_HWCAP` does not advertise them.

| One instruction among eight `add`s, ns a pass | Before | After |
|---|---|---|
| `faddp s` | 47.8 | 1.26 |
| `scvtf .4s, #15` | 56.1 | 1.14 |
| `fcvtpu x, s` | 43.3 | 2.06 |
| `sqadd .4s` | 90.6 | 1.63 |
| three `sqadd .4s` alone | 307 | 2.29 |
| (native sibling, eight `add`s and `add .4s`) | 1.13 | 1.15 |

Nine game-style kernels rebuilt from engine shapes and kept outside the tree
(hash, VM loop, audio mixer, collide, particles, cull, anim, skinning, matmul),
per steady-state frame, cycles against native: the audio mixer went from 189 to
6.6 times (host instructions per guest instruction 116 to 6.1). The other eight
moved within noise against the binary before this change (cycles within 4%,
instructions within 1%). Checksums equal native for all nine. Timed inside the
program (three interleaved runs, `taskset -c 3`, governor `performance`, load
about 2 to 4): hash 1.62, vm 0.61, audiomix 6.9, collide 5.0, particles 3.7,
cull 13.3, anim 8.8, skinning 3.3, matmul 3.9 times native; geometric mean 3.9,
3.6 without the audio mixer. Those figures also include the then-uncommitted
shuffle, element insert and lane-load changes, which are what moved skinning,
collide and anim.

Checked: `jit_native_simd_gen` now adds 64 integer-corner inputs per encoding
and hashes FPSR.QC with v2; all 3,909 accepted encodings equal QEMU 11.1.3 in the
JIT, in the interpreter and through the helper host test. It pins the register
fields, so `sequence_fuzz.py` was run with its pool biased to the new words
(random registers, element indices and immediates, mixed with other FP/SIMD
words): 9,600 sequences of up to 12 and, with the conversions added, 12,000 of
up to 24 instructions, no mismatch in either engine against QEMU. The new
`jit_fcvt_unsigned` checks 120,000 conversions against integer arithmetic on the
input bits (QEMU passes it too). The new FP paths share the limits of the other
native FP code: FPCR rounding modes, FZ and the IEEE exception flags are not
modelled.

`generated-check`, `make verify` (115 differential fixtures, 18 threaded oracle
runs), the strict `jit|simd|fp` filter (105 of 105), the strict toybox and
real-program suites (65 of 65) and the ART JNI bootstrap passed. Both new
fixtures also pass on a headless build made with GCC 13.3 in Ubuntu 24.04, there
again with AVX2 detection forced off (a throwaway copy; SRSHL/URSHL then take
the helper), and on `qemu-x86_64 -cpu Haswell` with the full build. A CPU model
without AVX2 could not be emulated here: this distribution's own libraries need
it. Clang accepts the changed files (syntax check only).

Not measured: games, Android media decoding, another physical machine and
`--fpcr` fuzzing. The kernels are not in the tree.

## The nine game-style kernels, rebuilt and re-measured (2026-12-03)

The set of 2026-11-23 was a reconstruction and was not kept, so its 4.8 times
native could not be re-run. Nine kernels were written again from the shapes that
section names: `hash` (open addressing, probe and lookup), `vm` (a bytecode over
eight registers), `audiomix` (16-bit PCM to float, clamps, back to int),
`collide` (sphere against a box), `particles` (structure of arrays, gravity,
drag, bounce), `cull` (six planes, early out), `anim` (two keyframes blended per
bone), `skinning` (four bones a vertex, matrix times vector) and `matmul` (4x4,
512 times a frame, chained). One source, clang 23.1.5, built for AArch64
(static) and for x86-64-v3, `-O3 -ffp-contract=off` on both, so the checksums
can be compared; they were equal in every run.

Method: `taskset -c 3`, three interleaved native and guest runs, medians; per
kernel 50 warm-up frames, then 300 timed frames with `clock_gettime` in the
program, so translation is not in the figure. The guest is this tree's root
`bifrost-emu` (2.0.0-rc.3, built 2026-12-03 05:56, HEAD `ef271d0a`; the four
uncommitted Source edits are Tracy zones, inert without `BIFROST_PROF=tracy`).
The governor was `powersave`: `performance` needs a password here.

| Kernel | Native ns/frame | Guest ns/frame | Times native |
|---|---|---|---|
| hash | 17,692 | 29,413 | 1.66 |
| vm | 11,820 | 7,308 | 0.62 |
| audiomix | 1,625 | 304,892 | 187.7 |
| collide | 1,507 | 14,146 | 9.4 |
| particles | 9,242 | 34,911 | 3.8 |
| cull | 1,990 | 24,258 | 12.2 |
| anim | 9,335 | 100,874 | 10.8 |
| skinning | 9,614 | 83,706 | 8.7 |
| matmul | 9,491 | 38,696 | 4.1 |

Geometric mean over the nine: 6.8 times native, 14.7% of native. Without the
audio mixer, 4.5 times, 22.2%. The 4.8 times of 2026-11-23 is not a number to
compare against: different source, another machine state, and the commits in
between.

Two rows are not the JIT's steady state:

- **The audio mixer's block runs in the interpreter.** `[JIT] code-shape`
  reports `interp_only=1`, and `BIFROST_FALLBACK_PROFILE` names its body: the
  hot pcs execute vector fixed-point converts such as `scvtf v9.4s, v9.4s, #15`
  (`0x4f31e529`). Neither generated table matches that form: `simd::classify`
  returns `UNKNOWN`, and `fpfixed::classify` knows only the SIMD-scalar form
  `0x5f...` (`scvtf d9, d9, #15`). So each one is a `CALL_INTERP`, and the block
  trips `BlockAnalysis.cpp`'s demotion: 17 pcs run 89,600 times each. The same
  source built with `-fno-vectorize -fno-slp-vectorize` has no such op and
  runs 45.2 us a frame in the guest, 27 times the 1.6 us vectorised native
  build; the native no-vector build was not measured, so that pair is
  incomplete. Lowering the vector form would reach this kernel; the other eight
  do not hit it.
- **`vm` is 0.62 times native:** the guest is faster than native. Not explained;
  the native build's four-way switch code is the likely place, and it was
  not investigated.

Checked: the checksums are equal in every run. Native run to run stayed within
10% of its median except `skinning` (9.47-10.77 us, 13%) and `cull` (1.79-2.10
us).

The native reference is real code, not a loop the compiler removed: the audio
mixer stays linear at 1,648 to 1,699 ns a frame from 300 to 4,800 frames (32 G
instructions over 5,100). But the ratio moves with the machine. A later run of
the same build put native at 1,933 ns a frame, so the same guest time reads 158
times, not 188: 187.7 is the top of a 158 to 188 range, not a fixed number.

Not measured: CoreMark again, games, another machine, code placement, the audio
mixer's native no-vector build. The nine kernels are not in the tree, so the set
cannot be re-run from a checkout; it has to be written again.

## rc.3 measurements (2026-12-03)

The figures of [PERFORMANCE.md](../../../../Docs/Development/PERFORMANCE.md) for 2.0.0-rc.3. The build is this checkout's (`bifrost-emu 2.0.0-rc.3`, HEAD `2a362770`,
built 2026-12-03), full SDL/GL configuration; nothing was rebuilt or reverted for the run, and no `BIFROST_` switch was set.
`Tests/Unit/coremark.elf 0 0 0 250000` (250,000 iterations, so every run lasts over ten seconds; `crclist` 0xe714 and `crcfinal` 0x5275
in every run, which QEMU 11.1.3 also prints at that count), pinned to core 3 with the governor on `performance`, three rounds. Native is
upstream `eembc/coremark` at `1f483d5` built `gcc 16.2.1 -O2`, 400,000 iterations, three rounds on the same core. QEMU is 11.1.3 user
mode on the same guest binary, one round.

| Round | rc.3 it/s | Native it/s |
|---|---|---|
| 1 | 22,839 | 38,688 |
| 2 | 23,330 | 38,892 |
| 3 | 23,003 | 38,458 |

Medians: 23,003 against native 38,688, so 59.5% of native and +5.7% over rc.2's 21,768. QEMU measured 8,028, so rc.3 is 2.86 times it.
The same binary at the 200,000 iterations the runner uses lasts 8.6-8.7 s a run, under CoreMark's ten-second floor, and measured 23,071;
native at 600,000 measured 38,797, so the iteration count moves the rate by under 0.5%.

Host instructions, one round each with `perf stat -e instructions:u,cycles:u` on the same core: a 300,000-iteration run retires 194.6 G
(649k an iteration, 129.8 G at 200,000, as the commit itself measured) at 3.36 IPC, against native's 131.2 G at 400,000 (328k an
iteration) at 2.87 IPC. The JIT retires 1.98 times as many instructions and takes 1.69 times the time, because translated code retires
them faster.

Not re-measured: CoreMark with several threads, the `bench_*` programs, translation time, and interpreter mode (250,000 iterations there
would take about 18 minutes).

## Carry goes on through short straight jumps (2026-12-03)

The first step suggested after the kept loop (next section) was to drop its per-pass NZCV store. It was skipped: the scratch build
there measured -1.04% cycles for the loop alone and -1.19% with the store dropped, so the store is worth about 0.15%, and dropping
it soundly needs lazy flags across the back edge or a recompute at the exit. The step taken instead joins acyclic edges: a Carry
block goes on through an unconditional `b` (`jump_tail_length`, `kCarryJumpTail`). The main CoreMark win is the shared
`str x3, [x5]; ret` ending of `core_state_transition`, which now runs in each block that jumps to it.

How the rule was found, all on a 5800X3D pinned to core 6, instructions:u and cycles:u, base `fc4a475c`:

- Following every `b` (except into the block's own start, code it holds, or a native libc routine) cost `bench_fib` +0.85%
  instructions and about +2% cycles: followed jumps closed short loops (self-loops 11 -> 15) that ran a few passes per entry.
  Refusing a path that branches back to the block's start or to the target fixed that.
- With no length cap: CoreMark 200,000 iterations -1.43% instructions, cycles median -0.27%; ART JNI bootstrap (five runs each)
  +0.96% instructions, +1.7% cycles median, compile time +1.2%. The extra was translation (emulator samples +2.2%, spread over
  `optimize_ir`, `decode`, `translate_mem`, `translate_to_ir`; the walk itself 6 samples): every block that jumps to a tail
  translates its own copy. JIT code samples fell 0.7%.
- A cap sweep (instructions; CoreMark with `-v`, whose base is 149.484G, so only comparable within the column):

  | Cap | CoreMark (-v) | bench_fib | ART bootstrap (3 runs) | Jumps followed in ART |
  |---|---|---|---|---|
  | none | 146.636G | 1.11145G | 6.915-6.936G | 1,597 |
  | 4 | 148.153G | 1.11618G | 6.843-6.856G | 240 |
  | 8 | 147.902G | 1.11284G | 6.851-6.857G | 464 |
  | 16 | 146.682G | 1.11147G | 6.870-6.873G | 849 |
  | 32 | 146.639G | 1.11148G | 6.895-6.897G | 1,326 |

  Base: fib 1.1158G, ART 6.844-6.855G.
- At cap 16, `bench_sort` ran 0.36% fewer instructions but +1.72% cycles (seven runs, median; best +1.94%). musl's smoothsort
  `sift` reaches its loop head `0x55cc` through `b` from two paths: `0x566c` after `sub w19, w19, #1` and `0x5670` after
  `sub w19, w19, #2`. Each block copied the head, and the `0x5670` copy, where `b.le` at `0x55d4` (w19 <= 1) is mostly taken,
  flipped that branch. The decision is shared per branch pc, so the 10-instruction retranslation of `0x5670` left at `0x55d8` at
  every pass that went on (samples at `0x55d8`: 2 -> 74); the single `0x55cc` block of the base had seen both paths and never
  flipped. With `BIFROST_NO_CARRY_FOLLOW=1` in both builds the cap-16 build was neutral (-0.14% median). A tail with a forward
  conditional branch is now refused, which keeps every copied branch out of a shared decision.

Final rule, cap 16 and straight tails, against the same base:

| | Instructions | Cycles |
|---|---|---|
| CoreMark 200,000 iterations (cycles: seven rounds alternating base, cap 16 alone, final) | 131.659G -> 129.849G (-1.38%) | median -1.56%, best -1.41% (cap 16 alone: -1.82%, -1.63%; ranges overlap) |
| `bench_fib`, three runs | -0.38% | median -0.93%, best -1.24% |
| `bench_sort`, three runs | +0.02% | median -0.97%, best +0.42% |
| ART JNI bootstrap, five runs, all passed | 6.849G -> 6.854G (+0.08%) | median +0.16%, ranges overlap; compile time +0.55% |

`memcpy`, `matrix`, `mips`, `dispatch` and `directbl` stayed within 0.07% in instructions and moved both ways in cycles by up
to 2% (three runs). In ART 394-397 jumps were followed. All CoreMark runs gave CRC 0x4983. One CoreMark run of the five-pair A/B
took 53.6G cycles against 38.2-38.5G for the others and was left out of the comparison.

A followed run is counted on the last entry of `inlined_ranges_`. Leaf inlining also appends there, but it turns Carry
formation off (`side_exits_allowed`), so no leaf is inlined inside a followed run; a fix for that case was dropped as
unreachable. A call ends the walk, which matches blocks only while chain-skip ends them at calls. With `BIFROST_NO_CHAIN_SKIP=1`
the copy goes on past the call, and its exits can lie below the block's start. The old unsigned `branch_off` dropped the profile
of such a block: the unsigned build follows the jump in `jit_carry_follow jump` with chain-skip off but flips nothing. With the
signed offset it flips the branch.

Checked: `jit_carry_follow` (32 checks), `make verify` (114 differential fixtures, 18 threaded oracle runs) and
`run_tests.sh --strict --filter 'jit|carry|native_libc|side_exit|selfloop|fork_jit|mt_'`, 66 of 66 on the final build.
An earlier run of that filter failed `carry_report`, which also fails on the base binary (1 of 20 runs there, 2 of 20 on this
one). It runs with Carry off, and its sampled loop sometimes shows only 2 or 3 of its 4 blocks and 4 registers. Not tested:
any game, and the headless build. Loops of several blocks are still not formed: a jump whose path leads back to the block's
start is refused.

## Carry keeps the loops its follow closes (2026-12-02)

The region model (`Docs/Development/JIT.md`, retaining guest state across regions) puts about 45% of CoreMark's modeled saving in loops made of
several blocks (25.1% of cycles with loops in regions, 13.7% acyclic). Joining the two blocks of `core_state_transition`'s digit loop
(`0x402900` and `0x40299c`) was modeled at -1.0% ops and -1.2% cycles. Carry follow should already form that loop: following the
`b.ne` at `0x402918` makes `0x402900` branch back to itself. It formed and then came apart, for two reasons:

- The profile counted entries. A self-loop's back edge jumps past the entry's budget check, and an exit is taken at most once per
  entry, so the exit most runs leave the loop by looked like the hot side and following it broke the loop. The back edge now spends
  the budget too (`emit_selfloop_backedge`) and leaves through its own exit when it is spent; `carry_trip` divides by passes.
- `carry_trip` toggled the shared follow decision. Block `0x402908`, translated before the flip, tripped asking for the same follow
  (57@4, 903@10) and its toggle erased the loop's (trip log with only the first fix: `0x402900` pick=2 with 0@4 138@c 735@18, then
  `0x402908` pick=1, then `0x402900` pick=-1 with 136@c 149@18). The trip now sets the decision from the exit's `flipped` bit.

CoreMark 250,000 iterations, `taskset -c 6`, five alternating pairs, all validated, base `75807435`:

| | Instructions | Cycles (mean) | Cycles (best) | Iterations/s |
|---|---|---|---|---|
| base | 165.472G | 48.469G | 48.259G | 22,905 |
| fixed | 164.506G (-0.58%) | 48.210G (-0.53%) | 47.830G (-0.89%) | 23,030 (+0.55%) |

At 30,000 iterations with `-v`, executed blocks fell from 1,133,498,819 to 1,100,621,350; carry follow profiled/trips/flips went
from 104/98/36 to 98/93/29. Against the model, on a scratch binary at 200,000 iterations: keeping the loop gave -0.52% instructions
and -1.04% cycles, and also dropping the per-pass NZCV store (an unsound switch) gave -1.09% and -1.19%, so the model's -1.2%
matches a loop that keeps everything in registers. The kept loop still stores NZCV on every pass: `flags_loop_carried_` is set
because the target of its mid-block `cbz` exit is not proven flag-dead. Removing that needs lazy flags across the back edge or a
recompute at the exit. Leaving loop blocks unprofiled also kept the loop, but executed more blocks (1,110,940,366 at 30,000
iterations) and was dropped.

Bench programs, three runs each, minimum cycles: `mips`, `memcpy`, `sort`, `matrix`, `dispatch` and `directbl` moved within
0.01% in instructions and within 1% in cycles, both ways. `fib` rose 0.55% in instructions, and its cycles stayed within noise
(seven runs, medians +0.4%, ranges overlap). Three trips measured its branch `0x400954` taken 655, 723 and 733 times in 1,024. The
old toggle undid the first one's follow at the second and refused the third at the two-flip limit; now the follow stays, and that
path executes 2.5% more blocks (28.77M to 29.48M). Whether "taken more than half the time" is the right rule for recursive code
was not looked into. ART JNI bootstrap, five runs each: all passed, instructions flat (medians 6.600G and 6.599G), cycles medians
3.752G to 3.730G with overlapping ranges; flips 587 to 547.

`jit_carry_follow` gained `loop` and `loop-mt` modes (`close_loop`, and `close_mid`, which enters past the head): the base binary
flips the branch twice in both, and a scratch build with either fix alone flips it twice too; with both it is flipped once. Running
`close_mid` before the head was ever translated cut the head's translation at `close_mid`'s entry and the loop never formed, so
the fixture calls `close_loop` once first. Checked: `make verify` (114 differential fixtures, 18 threaded oracle runs) and
`run_tests.sh --strict` over the JIT filter, 66/66. Not covered: no game was run, and the `loop-mt` mode has one active thread
(the second only makes the code multithreaded). `matrix_test`'s hot loops are nested (inner self-loops at `0x401f84` and
`0x401de0`), so they need regions that hold a loop inside a loop.

## Recycling forgets the per-pc tables of freed code (2026-12-02)

Recycling freed the code but kept three per-pc tables for every pc ever translated (previous sections): `code_index_` listed a
retired pc until an invalidation visited its granules, `retired_pcs_` held every retired pc for the `recompiles` count, and
`mt_targets_` kept a record for every chain target, since an in-flight compile may hold a pointer to one. The side-table
compaction (when the side tables have doubled) now prunes all three: `code_index_` drops pcs not in `blocks_` (the rule
invalidation already used), `retired_pcs_` is emptied, and `sweep_edge_targets_locked` erases records with no in-edge, no block
and a `touched` epoch older than `jit_generations::passed_epoch()`. `edge_target` stamps `touched` at each lookup and
`reset_edge_targets` stamps every record, so a compile that found a record before the sweep has passed a dispatch boundary,
and so has ended, before the record can go.

Window-free A/B against the recycling commit (`df56935d`), three alternating runs each, medians, Ryzen 7 5800X3D:

| Workload | Wall | RSS | JIT metadata |
|---|---|---|---|
| ART bootstrap, 512 MiB | 1.034 -> 1.042 s | 193 -> 194 MB | 16.4 -> 16.5 MiB |
| ART bootstrap, 8 MiB | 1.185 -> 1.203 s (ranges overlap) | 148 -> 147 MB | 13.1 -> 10.8 MiB |
| 1M cold blocks, 1 thread, 16 MiB | 6.78 -> 6.67 s | 216 -> 158 MB | 74 -> 17 MiB |
| 1M cold blocks, 8 threads, 16 MiB | 1.887 -> 1.575 s | 306 -> 185 MB | 151 -> 21 MiB |
| 1M cold blocks, 8 threads, 128 MiB | 2.05 -> 2.06 s | 563 -> 523 MB | 265 -> 211 MiB |

The 8-thread 16 MiB run swept 1.29M records. At 128 MiB the gain is smaller: with 14 rounds the tables are pruned only a few
times, and the end state holds what grew since the last compaction. The worst compile stayed at 1.7-2.5 ms. Against the
renewal commit (`c7c366bf`) the 8-thread 16 MiB case is now 1.31 -> 1.58 s instead of 1.31 -> 1.89 s.

Checked: `run_tests.sh --strict --filter jit` 62/62 with `BIFROST_JIT_CACHE_MB=1` and 61/62 at the default budget, the one
failure being the `exec_jit` line-count flake fixed in the commit before (it failed 1 of 30 on `df56935d` too); `make verify`;
`jit_cache` now requires `records_swept` above zero at 1 MiB. Not run: any game or windowed app, a cache filling at 512 MiB.

## An exact back-reference index, and a million cold Lean blocks (2026-12-02)

Workload: a static AArch64 musl program of 316,800 generated C functions (gcc `-O2 -fwrapv`, no loops), each called once,
so every block is translated and run once. `BIFROST_CARRY=0`, one guest thread, `-v`. QEMU gives the same exit code.

- 1,010,089 blocks, 7,112,025 guest instructions: 7.04 instructions per block (the `code-shape` line; executed
  instructions over translated blocks, minus an empty program's, gives the same). 244 MB of code, 34.3 bytes per guest
  instruction, RSS ~695 MB.
- Compile time 6.60-6.79 s (6.5-6.7 us per block, ~0.94 us per guest instruction) over six runs, 88% of wall time.
- One compile per run took 0.32-0.38 s. `perf` put it in `add_back_ref`: at 1,000,000 entries the index was cleared and
  rebuilt from every live block (libc heap code, node allocation and vector growth), dropping nothing because no block had
  been retired. With 883,710 blocks (index 892,487 entries, under the cap) the worst compile was 62 ms.

Fix: the index is kept exact instead. A retired block leaves its targets' lists (one sorted pass per target), a replaced
entry drops its references in `publish_block` and stub registration, and lists saved across a retirement are put back
without the blocks it took (`restore_back_refs`). The cap and rebuild are gone. Same workload, three alternating pairs:
compile 6.60-6.61 s -> 6.16-6.22 s, worst compile 334-342 ms -> 58-64 ms, wall 7.44-7.54 s -> 7.01-7.07 s, index size
and RSS unchanged. The workload retires nothing, so the speed-up says nothing about the retire path's cost; its
correctness rests on the JIT tests. With a 16 MiB cache (110 recycling rounds, 954,182 blocks retired, one run each) the
index ended at 56,837 entries instead of 83,016, RSS 221 MB instead of 300 MB.

The remaining ~60 ms worst compile is `back_refs_` growing its bucket array: `perf` (10 kHz) found bursts in its
`_M_insert_unique_node` at 1.2, 2.5 and 5.0 s of about 8, 26 and 38 ms, one per doubling; the last, near 520k entries, is
the 59 ms compile. Only single-threaded guests are affected: `add_back_ref` returns at once when MT is active, so
multithreaded programs (every Android app) never had the old rebuild either.

## A full code cache recycles its oldest chunks (2026-12-02)

Before, a full cache was replaced as a whole (`renew_jit`) and every hot block was translated again: Solar Smash filled two
512 MiB caches, and 87% of the second one's blocks re-translated pcs of the first. Now the shared instance leases 256 KiB
chunks to every compiler, core included, and when a sixteenth of the budget is left it retires the blocks of the oldest eighth
of the sealed chunks and reuses their bytes once every thread has passed an epoch fence (guide: [A full cache](../JIT.md#a-full-cache)).
Renewal stays as the fallback (a thread in generated frames past 100 ms, nothing sealed, per-thread JITs).

The first version retired a whole batch under one hold of the table lock. Measured with a throwaway timer around the round
(8 threads, the 1M-block program below, 16 MiB cache): 160 rounds held the locks 555 ms in all, 3.5 ms on average and 10.4 ms
at most, 0.57 us per retired block, while the other threads waited 2,398 ms for the lock. At 128 MiB the worst compile stall
was 88-90 ms; a 512 MiB batch is about 250,000 blocks, about 140 ms at that rate. So in MT code the round now retires 1,024
blocks per hold (`kRetireSlice`, about 0.6 ms), checking each victim again under that hold, and `recycling_now_` keeps a lease
that fails meanwhile from renewing. Worst stall at 128 MiB: 1.9-2.1 ms. Slicing did not change throughput: the table lock is
near saturated by publications at 8 threads, so the retire work queues behind it either way (lock wait 3.7-4.0 s sliced,
2.1-2.4 s unsliced).

Window-free A/B against HEAD (`c7c366bf`, renewal), wall time, three alternating runs each, medians, Ryzen 7 5800X3D:

| Workload | HEAD | Recycling |
|---|---|---|
| ART bootstrap, 512 MiB (never fills) | 1.044 s | 1.045 s |
| ART bootstrap, 8 MiB (41 rounds, 82k blocks retired) | 1.325 s | 1.199 s |
| 1M cold blocks, 1 thread, 16 MiB (151 rounds) | 6.640 s | 6.879 s |
| 1M cold blocks, 8 threads, 16 MiB (160 rounds) | 1.312 s | 1.943 s (sliced 1.89-1.92 s) |
| 1M cold blocks, 8 threads, 128 MiB (14 rounds) | 1.575 s | 1.97 s (sliced 1.94-1.95 s) |

Recycling wins where hot code would be translated again (ART at 8 MiB, -9.5%) and loses where every block is new and runs
once, since a renewal drops such code for free: +3.6% on one thread, +25-48% with eight threads all compiling. CPU time
barely moves (user 8.5-8.6 s against 8.0-8.2 s at 16 MiB); the threads wait on the table lock.

Memory: the per-pc tables now outlive the code. At 128 MiB with 8 threads the JIT metadata was 266 MiB against 95 MiB
(`retired_pcs_` 28 MiB for 681k pcs, `mt_targets_` records 80 against 18 MiB, edges waiting for compaction 58 against 21 MiB,
code index 19 against 5 MiB), RSS 563 MB against 370 MB. They grow with every distinct pc ever translated, which in this
program is every block; a game that mostly translates the same code again grows far less. `retired_pcs_` only feeds the
`recompiles` count. (Compaction prunes them since: see "Recycling forgets the per-pc tables of freed code".)

Checked: `run_tests.sh --strict --filter jit` (62 of 62) at the default budget and with `BIFROST_JIT_CACHE_MB=1` exported,
`make verify` (114 differential fixtures, 18 threaded oracle runs), before and after slicing; all A/B runs exited 0 with the
same executed-instruction counts in single-thread runs. Not run: any game or app with a window, a cache that fills at the
default 512 MiB, per-thread JITs (`BIFROST_NO_SHARED_JIT`), and a recycle racing an `invalidate_all` between slices (reasoned
from the code: later slices find no blocks).

## Scalar SSA removed (2026-12-02)

`IR/SSA/` (837 lines), `Tests/Host/ir_ssa.cpp`, the `test-ir-ssa` rule and its place in `make verify`, `IRBlock::ssa_optimized` and the
`BIFROST_LEAN_SSA` / `BIFROST_NO_SSA` switches are gone. Since 2026-11-23 (below) the pass ran on no block unless `BIFROST_LEAN_SSA=1`
was set; the gate in `optimize_ir` never looked at Carry, so Carry blocks never ran it either, and the multi-block graph had had no user
since Tier-2 was removed. What it bought when it ran is in the 2026-11-23 section: 0.64% fewer CoreMark instructions for a third of
translation time. The Carry region design in the guide does not use it. Forwarding (`fwd_enabled`) now depends only on the request and
on the block having no atomics, which is what it was whenever SSA did not run.

Checked: full build (`USE_SDL2=1 USE_THUNK_GL=1 all lib`; the three `-Wstringop-overflow` warnings in `NativeStructure.cpp` come from the
unchanged file and appear on the previous commit too), `make verify` (114 differential fixtures, 18 threaded oracle runs) and
`run_tests.sh --strict --filter jit` (61 of 62; `jit_mt_publication` timed out while the header change made its library build a full
rebuild, and passed alone) and `window_bounds`. No game was run; generated code does not change when the switch is off.

## Soft pins: loop-invariant registers beside the pins (2026-11-29)

Asked for as "extend the register passing properly" for CoreMark. Reading the code first changed the target: the two matrix loops
the profile ranked (`0x401de0`, 6.7% of samples, and `0x401f84`, 10.9%) are single-block self-loops, not multi-block loops (the
"four-block loop" of the 11-29 profile was the outer loop). Each keeps seven guest registers live across iterations, and only four
fit in R12-R15: in `0x401de0` the pins went to x0, x2, x3 and the temporary x6, and every pass loaded w4, x21, w20 and x19 and
stored w5 (15 host instructions for 8 guest ones, unguarded Linux mode).

A fifth pin would need saving around every emitter that uses RAX/RCX/RDX/R8 as scratch and every memory slow path
(`MEM_CLOBBER`). Soft pins avoid that: up to three loop invariants in R9/R11/R8 as ordinary clean mappings, preloaded with the pins
and reloaded at the back edge when an emitter or the allocator took the register. Three things it took:

- The pin selection's temporary estimate charges each guarded access two to three scratch registers; with it, both loops had
  no room (4 pins + 6 estimated temporaries). An unguarded access is now charged one less for the soft-pin room only, and the
  room assumes at most three temporaries: the allocator's eviction is optimal once it sees the soft pins' reads.
- It did not see them: the use-scan skips `LOAD_REG`'s guest operand, so a soft pin looked dead and went first, as register
  passing had found for its copies. The soft pins' `LOAD_REG`s are now recorded uses.
- Reading where the soft pins are at the back-edge slot made `0x401de0` reload w20 every pass although R8 still held it: the
  fall-through path is compiled before the taken one and took R8 at compile time. The position is now read just before the
  jcc; the taken path up to the slot touches only RAX/RCX/RDX. In that loop the load into the pinned x6 still frees R8, so
  w20 is reloaded each pass: a copy in the body, a load and a jump through the reconcile stub, more than the load it replaced.
  `translate_block` now translates such a loop again with that register vetoed (the code-chunk overflow's rewind), except a
  loop with mid-block exits or a Carry profile, whose stubs a rewind would not take back.

CoreMark `0 0 0 200000` (crc 0x4983 every run), same binary, `BIFROST_NO_SOFT_PINS=1` against the default, five alternating pairs
pinned to core 3, `perf stat -e instructions:u,cycles:u`. Before the retry: instructions 132.450 G off, 134.310 G on (+1.4%);
cycles median 39.70 G off, 39.24 G on (-1.2%); 22,391 and 22,604 it/s. With the retry (load average 2.7, so cycles noisier):
132.432 G and 133.321 G (+0.7%); cycles median 39.41 G and 39.00 G (-1.0%); 22,551 and 22,763 it/s (+0.9%). Instructions cannot
drop: a load becomes a register copy and each loop entry adds up to three loads; the gain is loads leaving the load ports. Both
sessions point the same way but the cycle gain is the size of the noise, and no code placements were swept.

`jit_soft_pins` (42 checks: `b.hi`, `cbnz` and `tbnz` loops; a loop with more temporaries than registers, once plain and once with a
mid-block exit; a fault in the loop reporting every invariant; everything again with a second thread) passes under the JIT,
`--no-jit` and QEMU, and fails 6 checks on a build that skips the back-edge reload. It starts a thread and faults, so
`verify_jit.sh` runs it as a threaded oracle (under differential replay musl's `stlxr` in `pthread_create` diverged, the known
replay limit for exclusives). `make verify` and the JIT selection pass. Not tested: Android, where guarded accesses may take
R8/R9/R11 more often (not checked), any game, and the translation time the retries add.

**Removed the same day.** Solar Smash (Android, guarded memory) crashed twice in a row at about 33 s with soft pins on: ART's `StackVisitor::WalkStack` met a frame whose `ArtMethod` had a null declaring class and faulted in `ArtMethod::PrettyMethod` (`libart.so+0x234be4`, address 0x40). A third run at 60 Hz quit by itself at 46 s. One run with `BIFROST_NO_SOFT_PINS=1` and nothing else changed ran past 99 s without a fault, and soft pins were removed on that. **That was wrong:** the next run on the build without soft pins crashed the same way at 74 s, and later runs crashed or survived at random, so one clean run proved nothing and soft pins were never shown to cause the crash. They stay removed for their own sake: about 1% CoreMark cycles (0.7% more instructions), inside the noise, no game measured, and a compile retry plus a register contract every emitter must keep. The atomics emitter, one suspect, does evict R8/R9/R11 before using them (`flush_invalidate_host_regs`).

## rc.2 measurements (2026-11-29)

The figures of [PERFORMANCE.md](../../../../Docs/Development/PERFORMANCE.md) for 2.0.0-rc.2. Both builds from `git archive` of their commits (HEAD 9895a413 before the version
bump, and the `v2.0.0-rc.1` tag), full SDL/GL configuration, so no uncommitted work was in either. `Tests/Unit/coremark.elf 0 0 0 250000` (250,000 iterations
so every run lasts over ten seconds; crc 0x5275 every time), pinned to core 5 with `perf stat -e instructions:u,cycles:u`, three rounds taking turns. The
desktop was in use (two browsers and the compositor, load average about 5), so iterations per second carry that noise; instructions do not.

| Round | rc.1 it/s | rc.2 it/s | rc.1 instructions | rc.2 instructions | rc.1 cycles | rc.2 cycles |
|---|---|---|---|---|---|---|
| 1 | 19,197 | 21,522 | 199.116 G | 165.472 G | 57.69 G | 51.16 G |
| 2 | 19,821 | 21,768 | 199.116 G | 165.472 G | 55.85 G | 50.90 G |
| 3 | 20,537 | 22,614 | 199.116 G | 165.472 G | 53.90 G | 48.99 G |

Medians: 19,821 -> 21,768 it/s (+9.8%), instructions -16.9%, cycles -8.9%; rc.2 was ahead in every round. rc.1 itself measured 19,133 on 2026-11-25 with
200,000 iterations, so the two days differ by about 3.6% for the same build.

`bench_*` on rc.2, three runs per mode pinned to core 5, median of each program's own figure (wall time for `bench_mips`): fib 6.743 s and 0.056 s,
memcpy 202 and 12,750 MiB/s, qsort 4.248 s and 0.063 s, matrix 12.0 and 1,285.9 MFLOPS, `bench_mips` 15.141 s and 0.176 s. Every run printed its
VALID line. Not re-measured: CoreMark with several threads, translation time, native and QEMU.

## Splitting FrostJIT.hpp for maintenance (2026-11-29)

Asked for on maintainability grounds: 61 of the 102 JIT commits of the previous 30 days edited `Compiler/FrostJIT.hpp` (2,626 lines), and ten
files outside `Source/FrostJIT` included it, so most JIT changes rebuilt syscall, thread, loader and C API code too. Three pure moves, one commit
each: the emulator now reaches a JIT only through `Runtime/EmulatorBridge.hpp` (free functions forwarding to members, and `FrostJITPtr` with an
out-of-line deleter so `JitSet` and `GuestThread::jit` can be destroyed without the class); Lean's 21 per-block pre-scan members moved to
`Compiler/LeanPrescan.hpp`, a struct `FrostJIT` inherits privately so no use was renamed (`FrostJIT.hpp` -83 lines); and the named scans moved
from `BlockCompiler.cpp` to `Compiler/LeanPrescan.cpp` byte for byte (`BlockCompiler.cpp` 2,068 -> 1,796 lines).

CoreMark `0 0 0 200000`, `instructions:u`, three pinned runs per build, crc 0x4983 throughout: before 132,432,311,999-132,432,474,207; bridge
132,432,217,197-132,432,320,677; pre-scan struct 132,431,741,479-132,431,868,524 (about 0.0004% lower, slightly outside run-to-run spread: the
emulator's own code changes with the member layout); scans moved 132,431,735,056-132,431,959,387. After each step `make verify` (114
differential fixtures, 18 threaded oracles) and the 62 `--filter jit` entries passed, and the headless emulator and library built; after the
bridge, `test-capi` (57/57) and 24 of 25 fork/exec/thread entries passed (`test_fork_lock_contention` failed once and was set aside by the maintainer).

Trap met on the way: the second step first ran out of memory (4 GB plus 17.9 GB of swap before the OOM kill). Its build folder had been built
under an absolute and then a relative spelling of the same `BUILD_DIR`; the `.d` files name targets by spelling, so the header change rebuilt
almost nothing and 19 JIT objects compiled against the old layout were linked with new ones. An empty folder built it correctly. Measure from a
folder built with one spelling, and cap test runs with `MemorySwapMax=0` as well as `MemoryMax`.

Left for later (done on 2026-12-22): the register-passing and vector-cache state mix per-compile fields with per-JIT published tables (`reg_pass_`,
`reg_stubs_`) that the staged-compile adopt and clone paths handle, so moving them needs that reasoning, not just a move; the fold-ahead, FP-load,
lazy-load and scaled-add scans are still inline in `translate_block`. Not run: the full suite, `--no-jit`, games.

## Sign-extending loads into a pin, and CSEL's XZR register (2026-11-29)

Two emitter defects from an outside review, checked against the code. `scan_pin_dests` folds `LOAD_MEM`, `SEXT`, `STORE_REG` into one load
written straight into a pinned register and skips the `SEXT`, trusting `sext_load_`. Only the deferred-guard branch of `compile_guarded_mem`
honoured the request: its inline-guard branch and `compile_ir_mem`'s `LOAD_MEM` (taken when there are no fault sites, under
`BIFROST_JIT_SOFTWARE_GUARD=1` or when the SIGSEGV handler or the site table can't be set up) zero-extended, so `ldrsw x2, [x0]` in a self-loop with
`x2` pinned delivered the zero-extended word. Every `LOAD_MEM` emitter now asks `sext_load_requested` and sets `sext_load_done_`. The default
configuration was not affected (the Lean loop always defers guards).

`CSEL` with XZR as its first operand allocated the zero register without excluding the second operand's register; an `src2` dying at the op scores
best for eviction (and a clean dead architectural register can also come back through the register-passing hint), so the else-value copy would read
zero. Fixed by excluding `s2`. Not reachable today: the translator lowers XZR to `IMM 0` (`load_arm_reg`), `emit_csel` has no other callers and the
SSA builder rejects slot 32 as an operand, so no test reaches the path.

Tests: `jit_pin_inplace` gains `sext_pins` (four registers, so the loaded one is pinned: `ldrsw x`, `ldrsh w`, `ldrsb w` over negative data), and
`run_tests.sh` runs the fixture again with `BIFROST_JIT_SOFTWARE_GUARD=1` (`jit_pin_inplace_software_guard`). Before the fix that run fails 63 checks
(`ldrsw` sum `1f9fe02040`, expected `ffffffff9fe02040`); after it, both runs pass. `make verify` (114 differential fixtures, 18 threaded oracles)
and the 62 `--filter jit` suite entries pass; `jit_mt_publication` and `jit_profiler` first timed out while their `make lib` rebuilt the headless
library inside the test budget, and pass on a rerun.

Reviewed in the same pass, not changed: the direct `BL_CALL` completion-guard hole noted in `FrostJIT.cpp` stays inert while chain-skip is on (the
default turns `BL_CALL` off); `BIFROST_MALLOC_INTERP`'s quarantine is an off-by-default switch whose glibc offsets fit one libc build, and no open
corruption is on record.

## Guard gap below the window (2026-11-29, later)

`jit_window_bounds` failed 72 of 144 checks after the change below: its first pass runs unguarded code, and the window base plus a guest address in the
top page of the address space (or a negative offset from zero) landed on the read/write header page directly below the base. Loads returned the JIT's
own fields, the page-flag table's host address among them, and stores overwrote the software-check flag, the untag mask and the bound tables, all
without a guest fault. That change was tested with `--filter jit`, which matches entry names only; the entry is `window_bounds`. The header page now
ends `Memory::WINDOW_GUARD_GAP` (1 GiB) below the base and the gap is `PROT_NONE`, so a guest address from 2^64 - 1 GiB up faults at a registered site
and the interpreter raises the guest's SIGSEGV with that address (210 checks pass, QEMU 11.1.3 agrees on the new 2^64 - 1 GiB case). The untag `and` and
the software-check `cmp` lose their 8-bit displacement and grow by 3 bytes; the untag is emitted only for Android, which keeps its checks. Pointers
further below zero, and wild pointers past the window, still reach whatever the host maps there.

## Linux guests without the bound check (2026-11-29)

The maintainer chose the fastest form of the guard ceiling above: no check at all, accepting that a wild pointer past guest memory reaches host memory
(and faults only where nothing is mapped). `access_unguarded` compiles every plain scalar access as covered for a guest without Android pointer tags, in
the shared JIT, before any userfaultfd: the 64 TiB window is `PROT_NONE` where nothing is mapped, so guest pages still fault through host protection.
`redirect_memory_fault` now takes a SIGSEGV at a registered site whatever the address (a non-canonical one arrives with si_addr 0); `jit_fault_step`
replays the access in the interpreter, which raises the guest's SIGSEGV with the guest address. A page registered missing with userfaultfd reads zero on
the host, so the userfaultfd syscall renews the JIT (`Emulator::require_jit_guards`; with a retired instance still unreleased it invalidates everything
instead); waiting for the release there would deadlock when the syscall runs below native call frames (`jit_call_depth`), so code still running until
a thread's next dispatch boundary is the remaining window. Android opens its userfaultfd when libart loads, and never compiles unguarded code anyway
(the ART bootstrap reports 0 unguarded accesses).

CoreMark `0 0 0 200000`, six `TMPPAD` placements alternating against e5b6a52b (`perf stat`, a busier desktop than the earlier sweeps): cycles median
42.18 G -> 39.72 G (-5.8%), lower at all six; instructions 156.46 G -> 132.43 G (-15.4%); iterations per second median 19,703 -> 20,830 (+5.7%).
Five alternating unpadded runs without `perf` on a quieter desktop: 21,052 -> 22,616 iterations per second median (+7.4%; ranges 20,397-21,202 and
22,343-22,802), about 58.7% of the native 38,400-38,700 of 2026-11-25.

Tests: `jit_wild_pointer` (new) faults through addresses above the 48-bit user range; QEMU agrees on faults and pcs but reports si_addr 0 (it forwards
the host's non-canonical fault). `test_userfaultfd` now warms its hot loop before the first userfaultfd; without the renewal three of its checks fail.
`make verify` (114 differential fixtures, 18 threaded oracles), 68 JIT, userfaultfd and guard tests, 65 toybox and real-world tests pass.

Found on the way, not changed: for a Linux guest the emulator reports a tagged address's full value in si_addr, while Linux on arm64 strips the top
byte (TBI); QEMU follows Linux. Android guests already strip it.

Not measured: games (all Android, unchanged), Linux games, the game-style kernels.

## NZCV in self-loops: tried and dropped (2026-11-29)

Built on 5890c7a2 and not committed (the diff is gone with the job's temp directory). A self-loop's head on the second and later passes holds the flags
of the previous pass's last setter, but on the first pass those from before the loop, so a recompute there needs to know the pass. A byte in `CPU` padding
(`jit_nzcv_stale`, offset 277) was cleared on every loop entry and set after the head's last exit or access; the head's fault exits and `cbz`/`tbz` tails
recomputed when it was set, the back edge stored no NZCV, and its exits (the loop exit, the cold exit after the slot that the MT poll and stop check
reach) recomputed instead. A counter (`subs x, x, #1` writing its own input) recomputed from the result plus the constant. Loops without such a plan
stored the flags at the back edge when their head held an access or an exit, which fixes the case below.

`jit_nzcv_fault` gained loop probes (list search and counter, faults and `cbz` exits on the first and a later pass); QEMU passed them, and removing the
stale test, the side-exit recompute or the counter adjustment each failed them. But CoreMark got slower. Six placements: 21,120 -> 20,080 it/s median,
cycles +5.2%, instructions +1.56%. Instruction counts per part (CoreMark 50,000, toggles in a scratch build): the old back-edge rule with the plan +0.23%,
the plan without its stores +0.5%, the stricter back-edge rule alone +3.3%, both off identical to 5890c7a2. So the precise rule costs more than the
plan saves: loops whose head can fault used to skip the store, and now paid either the store or the marker every pass.

Still open: a self-loop that reads no flags before its first setter skips the back edge's NZCV store, so a fault in its head before that setter, or a
signal at the dispatcher after the MT poll leaves the loop, sees the flags of an older pass.

## Guard and loop-flag ceilings on 5890c7a2 (2026-11-29)

Scratch builds in the job's temp directory, not kept. CoreMark `0 0 0 200000` under `perf stat`, pinned, six `TMPPAD` placements alternating, CRC 0x4983
in every run.

- Guards: every non-`LDAR` scalar access compiled as covered (no gate compare, no page checks). Iterations per second median 20,111 -> 21,461 (+6.7%),
  cycles median 42.02 G -> 39.38 G (-6.3%), instructions 156.46 G -> 132.43 G (-15.4%). Close to the 2026-11-25 ceiling (+6.5% / +8.7%); a real
  replacement keeps part of it.
- NZCV in loops: dropping the packs before accesses and ALU ops inside self-loop blocks (with or without the back edge's) makes CoreMark trap at its own
  `brk #1000` (0x401784), so some of those flags are read before the next setter and deletion measures nothing. From the IBS profile of b8a52024: packs in
  self-loop blocks are 3.97% of host ops (before loads 1.55%, back edge 1.39%, `and` 0.47%, taken side exits 0.43%). A back-edge marker plus recompute
  in the readers' tails could remove perhaps 2.5-3% of ops; not built.

Both at their ceilings would put CoreMark near 22,000-22,500 it/s, about 57-58% of native; 60% (about 23,200) also needs less guest-register traffic.

## NZCV recomputed at faults instead of packed before accesses (2026-11-29)

The first lead of the next section. `clobber_flags` packed live host flags before every guarded access (the gate compare overwrites RFLAGS), although
in the hot cases the next `cmp` overwrites NZCV before anything reads it and only a fault in between needs it. Now the pack is skipped when the
block's next ADDS/SUBS/TST comes before any op outside a short list (plain ALU, guest-register moves, guarded loads and stores); with guarded accesses
in that window, their fault exits recompute NZCV from the setter's guest registers or constants, which nothing may write before the last of them.
Anything else compiled while that is pending stores the flags first. Loops are not covered: a recompute in a loop head would be wrong on the first
iteration, and the back edge's own skip (which ignores faults, the open "stale NZCV in fault frames" bug) is unchanged.

CoreMark `0 0 0 200000`, pinned, six `TMPPAD` placements, alternating, against b8a52024: instructions 158.48 G -> 156.46 G (-1.3%) at every placement;
cycles median 42.98 G -> 42.42 G (-1.3%), best 42.07 G -> 41.67 G, lower at all six. ART bootstrap (3 rounds): instructions 7.154-7.160 G -> 7.144-7.146 G,
cycles 4.17-4.20 G -> 4.18-4.22 G, translation 534-540 ms -> 542-545 ms (the look-ahead; about 1%), 1,160 fault exits with the recompute per run.

`jit_nzcv_fault` (new) faults inside such windows for every setter form and checks the signal frame; QEMU passes it, and a build without the recompute
fails 11 of its probes. `make verify` (114 differential fixtures, 17 threaded oracles), the 64 JIT tests and the 65 toybox and real-world tests pass.
Not measured: games, the game-style kernels.

## CoreMark by function and by kind of host op (2026-11-29)

Question: is call and return bookkeeping CoreMark's bottleneck? Method: b8a52024, `Tests/Unit/coremark.elf 0 0 0 200000` pinned to one core, `perf
record -e ibs_op/cnt_ctl=1,swfilt=1/u -c 20011 -p PID` for 4 s of steady state (252,118 ops), each sampled ip joined to its `BIFROST_REGALLOC_PROFILE`
row (block, guest pc, IR op, entry/exit/cold) and to its instruction, read from `/proc/PID/mem` while the run went on. Throwaway scripts in the job's
temp directory, not kept. Classes go by instruction shape, so they are approximate (a `cmp` that is guest work and an `add` that forms an address both
count as guest work).

| Kind of op | All | matrix_test 29.5% | core_bench_list 29.3% | core_state_transition 24.7% | core_bench_state 5.8% |
|---|---|---|---|---|---|
| guest work (ALU, compares, branches) | 29.9% | 37.2% | 19.8% | 25.9% | 20.8% |
| guard compare `cmp -N(%r10)` | 15.7% | 13.2% | 25.2% | 11.3% | 20.0% |
| guest memory access | 13.1% | 12.3% | 21.2% | 8.5% | 12.6% |
| guest register stores / loads | 10.2% / 10.1% | 8.5% / 17.3% | 5.6% / 4.6% | 13.4% / 7.2% | 20.3% / 14.3% |
| NZCV pack or load | 7.2% | 3.1% | 10.1% | 13.1% | 1.1% |
| register copies | 5.0% | 6.1% | 9.3% | 0.0% | 2.8% |
| chain and branch jumps | 3.1% | 1.8% | 3.3% | 4.8% | 5.3% |
| call, return, exit code, frame, pc store | 5.2% | 0.4% | 0.8% | 15.2% | 2.8% |

The crc functions (8.6%) and `cmp_complex` (1.9%) make up the rest; the emulator's C++ is 0.3%.

- Call and return bookkeeping is about 5% of CoreMark, a third of it in the state machine. It is not the bottleneck.
- NZCV packs: 2.8% of all samples sit at branches, 2.4% before loads, 0.6% at `and`, 0.7% in taken side exits. The two hottest sites are list loops
  (`0x400f58`-`0x400f6c`: `ldr; cbz; ldr; ldrsh; cmp; b.ne`), which pack every iteration only so that a fault in the next iteration's loads shows the
  previous `cmp`'s flags. Nothing else reads them, and the compare's inputs are intact at those loads, so fault recovery could recompute them. Done
  for straight-line code in the section above; those two list loops are loops, which it does not cover.
- The matrix loops at `0x401f84` (10.9%, a four-block loop in the loop report) and `0x401de0` (6.7%) reload five and four loop-invariant guest
  registers per pass: about 2.8% of all samples on those loads alone.

## Register entries under Lean first (2026-11-29)

Cause of the CoreMark loss left in the next section: `rp_select_entry` takes only registers its translated predecessors leave in host registers
when it has any, and a Lean predecessor is translated but leaves none (layout 0). A block promoted while all its predecessors were still Lean got no
register entry, so a predecessor promoted later had nothing for `rp_fixup_exit` to aim at. Fix: `rp_pred_layouts` leaves out a slot whose block is
not in `carry_hot_starts_` (a side-exit stub key maps to its block), as if that predecessor were untranslated. A false "maybe" counts the slot as before.

CoreMark `0 0 0 200000`, pinned, the same six `TMPPAD` placements (throwaway, not kept) for both builds:

| | Cycles, median of 6 (range) | Store-to-load forwards | Mispredictions |
|---|---|---|---|
| bfc3a014 | 42.96 G (42.62-44.14) | 5.21-5.34 G | 85-88 M |
| with the fix | 42.25 G (42.00-43.01) | 5.01-5.14 G | 87-88 M (119 M at pad 0) |

The earlier sweep of 096500a3 (before Lean first) had a median of 42.24 G, so CoreMark is back where it was; that sweep was not interleaved with
these. Instructions 158.45 G -> 158.48 G. A single unpadded A/B first showed the fix 1-2% slower with mispredictions up 30%: that placement is the
pad-0 row, the only one with the spike. Register-entry edges at the end of a run: CoreMark 139 -> 185 (but 282 edges into a plain entry of a block
that has one, against 96: entries now exist that a predecessor cannot cover), ART bootstrap 2,365 -> 2,721. ART bootstrap cycles 4.17-4.20 G before and
4.18-4.29 G after, translation 535-537 ms and 537-547 ms: overlapping, possibly up to 1% heavier. `make verify` and the 63 JIT tests pass.

## Lean first, Carry when hot (2026-11-29)

Question: can new code take Lean's translation and only hot code Carry's, so code that runs a few times stops paying for Carry? Built on the exit
profile's budget and trip: a Lean block that Carry would translate differently (a register entry, or formation outside a single-block loop) gets an
`int32_t` budget of `BIFROST_CARRY_AFTER` entries (default 2,048); the trip retires it and marks the pc hot, and the next translation is a Carry one.

Measured on this machine (Ryzen 7 5800X3D), CoreMark `0 0 0 200000` pinned to one core with `perf stat` user cycles, alternating builds, against a
`git archive` build of 096500a3:

| CoreMark | Instructions | Cycles (best of 3-5) |
|---|---|---|
| 096500a3 | 158.25 G | 42.07 G |
| first version (split at every known start) | 158.00 G | 43.51 G (+3.4%) |
| first version, `BIFROST_CARRY_AFTER=0` | 158.26 G | 42.07 G (same) |
| with `merge_known` for hot blocks (committed) | 158.45 G | 42.78 G (+1.7%) |

- The first version's loss grew with the threshold (1: +0.7%, 64: +2.3%, 2,048: +3.6%, 16,384: about +3.3%) at equal instructions, and held across eight
  code placements (a throwaway `TMPPAD` of 0 to 1,104 bytes before the cold stubs: base median 42.24 G, new 43.69 G). The cause: a hot block was translated
  when the Lean blocks around it existed, and formation stopped at each of their starts (the shorter-retranslation problem the exit profile's
  `merge_known` already fixed). With `merge_known` for hot blocks the loss halved.
- What is left comes from register passing: with `BIFROST_NO_REG_PASS=1` on both builds the new one is 1.8% faster (43.87 G against 44.69 G). A block that
  gets Carry while its predecessors are still Lean picks its register entry and its partial-entry stubs without their layouts (CoreMark: 139 edges
  into a register entry against 370, 2 stubs against 19). Fixed in the next section, which is above this one.
- Front-end counters did not explain the first version (fewer i-cache misses, 1.0e7 against 1.75e7); store-to-load forwards were up 10% and branch
  mispredictions 8%.

ART JNI bootstrap (window-free, `BIFROST_NO_ASLR=1 -v`, all threads, 3-4 alternating runs):

| ART bootstrap | Translation | User cycles |
|---|---|---|
| Carry off (`BIFROST_CARRY=0`) | 461-478 ms | 3.96-3.99 G |
| Lean first, 2,048 (committed) | 547-554 ms | 4.24-4.28 G |
| Lean first, 256 | 605-611 ms | 4.47-4.53 G |
| 096500a3 (Carry at once) | 594-615 ms | 4.30-4.43 G |

About 2,970 of 88,800 counted blocks were given Carry. Lean blocks are smaller (no formation), so the run translates 96k blocks against 65k. Most of the
remaining gap to Carry off is translation: the promotions plus about 1,600 exit-profile trips, each another Carry translation.

Checked: `make verify` (114 differential fixtures, 16 threaded oracles), the 63 JIT tests, and `jit_carry_follow` / `jit_reg_pass` with a new last run at
the default (blocks given Carry, a branch flipped, register entries used, four threads included). Differential replay runs under `BIFROST_JIT_VERIFY`,
which never uses Carry, so it checks no promoted block. Not measured: any game, the game-style kernels, memory at the cache limit, contention when
several threads promote at once.

## Exits that complete a successor's register entry (2026-11-28)

Question: why does one chain edge in three miss Carry's register entry (37% in this morning's Solar Smash run), and can that be
fixed cheaply? A temporary classifier in `chain_target_for` (not kept) sorted the plain-entry edges:

| | CoreMark (544 edges) | ART JNI start-up (27,862 edges) |
|---|---|---|
| slot leaves no copies | 79 | 2,173 |
| registers held, wrong host | 57 | 1,462 |
| registers not held | 66 | 3,132 |
| mixed | 12 | 461 |
| some covered, no stub | 3 | 1,957 |

The four-stub limit was hit for only 279 of 18,726 predecessor layouts. The cause is order: 34,008 blocks had a register entry but
only 18,726 predecessor layouts existed when they were compiled, so most predecessors come later, get no stub, and leave only what they
happened to touch. Such a predecessor does know the entry (`rp_prepare_hints` already looks up its static successors), so its exit now
moves the entry registers it holds in other hosts and loads the ones it lacks, when at least one is in place or movable.

The first version cleared a copy whenever its host was overwritten, also when that guest had already been moved to another host; on a
register exchange the slot then claimed `RP_HOSTS[-1]`. ART failed to verify `core-oj.jar`; the 129 standalone JIT tests never exchange.
A build with `cmp host, [cpu.regs+8g]; je; ud2` after the fix-ups found it (SIGILL in the JNI run) and passes after the fix, as do the unit
tests and kernels under it. The plan is now pure (`RegisterPassingPlan.hpp`) and `register_passing_plan` checks it on 201,155 layout
pairs (swaps, rotations, an exhaustive three-of-four set, random); with the old line it fails 37,473 of them.

Result: on the JNI run the register entry takes 75.2% of edges (61.2%) and the plain entry 20.7% (33.0%); wrong-host misses 1,462 → 334,
covered-but-no-stub 1,957 → 37. CoreMark plain entries 217 → 159. Run time does not show it on CoreMark: instructions +0.064% (moves
replace loads one for one), cycles inside the spread of four alternating runs; the game-style kernels are unchanged (their hot code is whole
loops now). Most loads moved from the successor's entry to the predecessor's exit rather than going away, so the gain, if any, is in code
with many short blocks; no game was measured. What remains is the two groups this cannot help: slots with no copies, and registers the
predecessor never held (moving those loads gains nothing).

## Solar Smash after the scalar-FP and loop-formation commits (2026-11-28)

The installed build (6124d078 and 9867fd92, byte-identical to the repo build), started unattended with
`BIFROST_PROF=1 BIFROST_STATS_PERIOD=30 asgard start com.paradyme.solarsmash` on the planet scene; the window was
closed at 74 s, so the usable report is the second one, 30–60 s after launch, which is loading and menu more than
play. One run, no A/B against the build before the commits (the user asked not to run it), so this is the
current shape, not a measured change.

JIT samples (9,088 on 149 threads): entry 18.9%, body 62.0%, exit 10.7%, cold 2.4%, shared stubs 6.0%. Body by
operation: guest state moves 31.8%, memory with guards 34.0%, FP and SIMD 13.2%, integer ALU 11.3%, branches
7.8%, flags 1.8%, helpers 0.1%; 17.8% of the body is in code with spills or reloads. SIGPROF: JIT 69.0%, dispatch
16.8%, translate 4.6%, interpreter 3.3%. Blocks average 7.4 guest instructions in the cache and 9.7 executed;
8,793 self-loops among 776,478 blocks. Register passing: 275,562 edges into the register entry, 66,865 into a
partial stub, 194,338 into the plain entry of a block that has one.

The entry and exit percentages say where CPU samples landed, not how often blocks entered or exited.
`BIFROST_PROF=1` sampled host PCs; `BIFROST_STATS_PERIOD=30` also enabled generated counters at block entries
and self-loop backedges. The sampler counted time spent updating them. That adds work to the entry
bucket and can change the overall split; the exit bucket also includes control-flow work beyond
register writeback. There's no matched stats-off run, so the roughly 30% combined share isn't a
measure of normal gameplay, of cross-block work a region could remove, or of latency or FPS.

## Loops cut by another block's start, and fcmp exits that keep a loop whole (2026-11-28)

Asked to remove block-entry vector loads, the kernel profile (IBS joined to `BIFROST_REGALLOC_PROFILE` rows of
kind `entry`/`exit`) put entry vector loads at 3.9–5.0% of generated-code samples (cull 14.0%) and exit
stores at 3.0–4.6%. The exit stores must stay (memory is authoritative, as for GPR register passing). Before
building vector register passing, the hot blocks were read, and the entries were mostly not chain edges at all:

- **anim.** Its 44-instruction loop (`0x401d00`, `b.ne` back at `0x401dac`) ran as three blocks of 9, 32 and 3.
  The block before the loop ran into it and stopped at the 32-instruction cap at `0x401d24`; the loop head,
  translated later, stopped at that known start. The existing rule only went on when the block at the split
  was a tail branching straight back to the head.
- **cull, particles.** Loops whose early-outs are `fcmp` + `b.cond`. Formation never made such a branch a
  mid-block exit (the compare fuses raw `ucomis` flags with a block-ending branch), so every compare ended a
  block of 5–12 instructions, and the cap split above happened here too.
- **skinning.** A loop body over 64 instructions, cut at the cap: inherent to the block limits, not changed.

Changes: at a known block start the loop head now also asks the words (`selfloop_extent`, and
`side_exit_loop_extent` for a loop whose inner branches all leave) and goes on when the loop closes on its own
start within twice the cap; a tail that loops to itself still splits. A `b.cond` after an `FP_CMP` may be a
mid-block exit, and the compare then takes its SUB-convention host-flag form (`seta`/`setb`/`cmovp`/`cmp`)
instead of the raw fusion, which `compile_cond_side_exit` and its tail already handle. Allowing it for every
Carry-formed branch made collide +11.3% instructions and +3.7% cycles (the costlier compare on exits that are
taken often, with no loop to merge), so outside a loop exit it stays a block end.

Cycles, minimum of five alternating runs on one pinned core, against the build before these changes: anim
−10.3% (instructions −13.9%), particles −7.6% (−12.7%), cull −3.9% (−5.4%); skinning, matmul, collide and
audiomix within ±0.5% with unchanged instruction counts. CoreMark (200,000 iterations, CRC 0x4983 every run):
instructions +0.12%, cycles inside the spread of three alternating runs. Checksums equal the native x86 build.

`jit_mt_publication` required the old split for a 34-instruction loop whose interior block was translated first
and stopped at the cap (its words were then read only from cached metadata, to avoid speculative guest reads;
`selfloop_extent` now reads mapped executable pages as a hint). The check now expects the whole loop through
the known entry (34) and still the split for a tail that loops to itself. New `fcmp_loop_exit`: an fcmp
early-out loop for all 14 conditions, single and double, over every outcome (unordered, ±0, infinities,
subnormals), checking the exit index and exact NZCV; 26 nops make the block before the loop stop inside it.
The old build forms none of its 28 loops as one block, the new one all 28; both pass. `make verify` (114
fixtures, 16 threaded) and the 117 tests of the JIT/FP/NEON/Carry filter pass. Not done: vector register
passing across chain edges, no game measured, code placement not varied.

## Scalar float blocks in the vector cache, and operand copies that do not chain (2026-11-28)

The plan was to keep the vector cache alive across `LDXR_FAST` and `STLR_FAST`, which the boundary counter
ranked first (8,000 of 16,000). That counter turned out to count inside `vec_inst_effects`, which admission
runs on every op of every block, vector code or not, and emission runs again: it counted exclusives in
translated code, not cache teardowns in hot code. It now counts in `compile_ir_inst`, once per boundary
emitted in a block that keeps vectors in registers, and still per translation.

What runs instead was measured on the game-style kernels (IBS ops joined to `BIFROST_REGALLOC_PROFILE` rows
and the `BIFROST_JIT_DUMP` code). Guest vector-state moves were 15–24% of the samples in generated code
(audiomix 36%, cull 23%). In the scalar kernels most of it was the lo-only FP cache: `movsd %xmmN, v_hi` after
every scalar result (anim 8.4% of block samples; about 60% of those repeated a store the block had already
made to the same register), plus 8-byte entry loads (5.5%) and exit stores (3.2%). The full vector cache already
compiles scalar ops and zeroes the upper half in the XMM, but `vec_cache_may_enable` required one non-scalar
op, so pure scalar blocks kept the lo-only cache, a choice made when scalar ops entered the full cache, not a
measured one.

Dropping that requirement cut host instructions per frame by 13–22% (skinning −21.8%, matmul −21.0%, anim
−19.9%, particles −16.3%, cull −14.1%, collide −13.0%; audiomix, hash and vm unchanged) but made three kernels
slower in cycles (anim +27%, skinning +17.7%, matmul +11.1%). Store-forwarding failures fell
(`ls_bad_status2.stli_other` 2.46M → 1.97M on anim); FP-scheduler-full stalls rose from 1.4M to 227M and
FP-register-file stalls from 89M to 226M. Every scalar op began with a reg-reg `movss %xmmS, %xmm0`, which
merges into XMM0's upper bits and so waits for the previous op's result there. The `pxor %xmm0, %xmm0` of each
`v_hi` zero store had been breaking that chain; without it a whole block was one dependency. The same `pxor` is
why replacing it with `mov qword [v_hi], 0` measured 30% slower on cull and collide on 2026-11-10, "cause not
established" until now. `fp_load_operand` now copies with `movaps` (all callers pass scratch XMM0–2, and no
consumer reads a scratch register above the operand's width).

Cycles, minimum of five alternating runs on one pinned core, against the build before both changes:

| kernel | both changes | `movaps` only |
|---|---|---|
| anim | −23.1% | −8.8% |
| cull | −24.5% | −22.9% |
| skinning | −10.8% | −2.7% |
| particles | −8.3% | −1.5% |
| matmul | −1.6% | −0.4% |
| collide | −0.8% | −0.1% |
| audiomix | +0.8% | −0.1% |

Checksums match the native x86 build of the same kernels for both rep counts. `jit_fp_ldst_cache` (QEMU
hashes of compiler-generated scalar loops, upper lanes included) now runs with no lo-only cache load at all
(144 before, 0 after) and passes, as do `make verify` (113 fixtures, 16 threaded), the 101 tests of
`--filter 'jit|simd|fp'` and the NEON/float tests outside that filter. Code placement was not varied (the
kernel numbers can move several percent with it), no game was measured, and CoreMark was not rerun (it has no
float code). The `mov qword [v_hi], 0` form and skipping repeated zero stores in the lo-only fallback were not
tried again.

## The vector fcvt* forms without the helper (2026-11-28)

`run<RoundConvertFp>` was 2.89% of the game's host instructions on the beam scene and 1.95% on the planet
scene after the change below. FCVTN, FCVTP and FCVTM on `.4s` and `.2s` are now compiled in the block.

The body rounds with `ROUNDPS` (mode N, P, M) and converts with `CVTTPS2DQ`, which is exact for a lane that
is in range. Everything else takes the interpreter step through the existing exception guard, which already
gets ARM's result and FPSR bits right:

- any NaN, or `|rounded| >= 2^31`;
- for the unsigned forms, any negative lane (their low bound is 0), so both forms share one range test. The
  price is that unsigned lanes in `2^31..2^32` take the step: a float32 cannot subtract `2^31` exactly, so
  the usual bias trick loses the low bits (measured: 1.5 came back as 0);
- any input at all when FPCR.FZ is set, because flushing denormal inputs to zero and reporting IDC is not in
  the fast path. With FZ clear a denormal input is exact in the fast path: it rounds to 0, +1 or -1 and
  sets IXC, as ARM does.

In range the only bit left is IXC, set from one `cmpneqps` plus `movmskps`. FCVTA's ties-away rounding has no
`ROUNDPS` mode and the `.2d` forms have no SSE conversion to 64-bit integers, so both keep the helper, as
`native_simd_inlinable` states.

Workload: 5,000,000 iterations of `fcvtns` and nothing else in the loop (`ldr q1` / `fcvtns` / `str q0` /
`subs` / `b.ne`), `perf stat -e instructions:u`, on this build: 379,078,640 with the inlined `.4s` form,
1,129,047,837 with the `.2d` form that still calls the helper, and 253,991,355 for the same loop without the
conversion. That is about 25 host instructions an iteration for the inlined form, 175 for the helper — which
converts half as many lanes — over a floor of 51.

Two earlier versions of this probe were wrong and their numbers are not results about this change. The first
put `3e9` in one lane, above `2^31`, so every iteration took the interpreter step (1,702 an iteration). The
second mixed the conversion with an `fadd`, which the interpreter serves through `exec_simd_three`, so the add
owning 46% of the profile hid what the conversion cost; its 1,196 → 944 across the two builds is a true A/B of
this change only because the add is the same in both.

Two encoding errors were caught before that number, both by assembling the bytes with `as` and reading them
back with `objdump` instead of trusting the opcode from memory: `CVTTPS2DQ` is `F3 0F 5B /r` (written as `F3
0F 2B`, which is `MOVNTSS` and took a SIGILL), and `psrld` then `pslld` restores the sign bit, so taking the
absolute value needs `pslld` first.

Checks: `jit_fcvt_fpsr` (648 cases: eight encodings, three arrangements, FPCR.FZ clear and set, boundaries,
NaN, subnormals) matches QEMU under the JIT and `--no-jit`; `jit_native_simd_gen` passes all 2,208 encodings;
`make test-native-simd-helpers` 2,208; `jit_simd_fixconv` 35/35; `jit_simd_recip` 45/45;
`run_tests.sh --unit --filter jit --strict` 57/57.

Not measured: the game. The helper's share of a game profile has not been re-measured with this change. The
number above is a tight loop; a scene with many out-of-range values, or negative ones converted as unsigned,
pushes more of its work into the interpreter step.

## The host FP environment without libm (2026-11-28)

`RecipFpEnv` kept the host FP environment private to one instruction with `feholdexcept`, `fesetround`,
`fetestexcept` and `fesetenv` — four libm calls each time, for every reciprocal estimate and every vector
round-to-integer conversion (`fcvtns` and the other seven). MXCSR already holds the rounding control, the status
flags and the flush-to-zero bits, so `stmxcsr`/`ldmxcsr` do the same work in two instructions. FPCR.RMode
{nearest, +inf, -inf, zero} maps onto MXCSR.RC {nearest, down, up, zero}; the status flags are cleared on entry, so
what the destructor reads is this instruction's own exceptions, and bits 6-15 (including flush-to-zero) are carried
over as they were.

Workload: a loop of 5,000,000 `fcvtns v0.4s, v1.4s` with a dependent add, host instructions from
`perf stat -e instructions:u`: 6,749,204,999 → 6,049,081,160. That is 1,350 → 1,210 instructions an operation, 140
fewer each.

On the game (planet scene, no beam, 45 s): the four libm symbols and their PLT stubs are gone from the profile,
where the same scene spent 5.22% of its host instructions in them before. Frame numbers are not comparable between
these runs (p99 moved from 83 to 311 ms on GC), so this is the symbol and per-operation result, not a frame-rate
claim.

Checks: the generated `jit_native_simd_gen` fixture — QEMU-recorded hashes over every enumerated encoding, with
FPCR.DN clear and set — is byte-identical under the JIT, under `--no-jit` and under QEMU. `jit_simd_recip` passes its
45 checks, the FPSR ones included, and `jit_simd_fixconv` matches QEMU. QEMU still disagrees with `jit_simd_recip`
on three undefined encodings that the emulator traps and QEMU does not; that predates this change.

The new `jit_fcvt_fpsr` fixture — the eight encodings, the `.4s`/`.2s`/`.2d` arrangements, FPCR.FZ clear and set,
and inputs on the boundaries — found a bug that predates this work: `fcvtnu`, `fcvtpu` and `fcvtmu` of a negative
number set IXC as well as IOC, in 32 of 648 cases; the lane values were right and the pre-change build printed the
same 32 lines. The lanes mark such a value invalid and skip the inexact branch, but `RecipFpEnv` merged the host's
own inexact flag for the conversion on top. The FCVT forms now build their FPSR bits themselves and pass
`collect_host = false`, so nothing of the host's leaks into the guest; that also means no `fesetround`-style dance is
needed before the conversions. Fixture and emulator now agree with QEMU on all 648 cases, JIT and `--no-jit` alike.

Still in the helper: the conversion body itself — round to the opcode's mode, saturate, NaN to zero, and the IOC/IXC
bits — and the `.2d` forms, which have no SSE conversion to 64-bit integers. Inlining those is the next step.

## Single-lane ld1/st1 run in the block (2026-11-28)

Workload: a loop of `ld1 {v0.s}[1]` and `st1 {v0.s}[1]` run 5,000,000 times (`perf stat -e instructions:u`), and
`Tests/Unit/jit_neon_struct.c` for values and faults. Before: 7,287,308,000 host instructions and 464 ms. After:
567,049,000 and 60 ms. That is 1,457 → 113 instructions an iteration, about 670 fewer for each lane op — most of it
the block end and dispatcher round trip that every helper call cost, not the helper's body. The loop is nothing but
those two instructions, so this is the ceiling; a game gains only its share of them.

The IR op is `SIMD_STRUCT_LANE`: one element of each named register at `base + i*size`, with the post-index as separate
IR. It is a cached vector op, not a memory boundary — a load reads and writes its destination, so the allocator has the
register in an XMM and the lane goes in with `pinsrd`/`pinsrw`/`pinsrb` (or comes out with `pextr*`) with no writeback
and no dispatcher round trip. Hosts without SSE4.1 step the instruction in the interpreter instead.

QEMU was the reference for the semantics, and settled one thing the earlier entry got wrong for this form: a 64-bit
arrangement keeps its upper half on a lane load, it is not cleared (that clearing belongs to the multiple-structure
`ld1`). Only the named lane changes, and the post-index immediate is `count*size` (4 for one register, 8 for two).

`LD2R`-`LD4R`, `.1D` (Q=0) and register lists that wrap past V31 still reach `native_structure`; on this test the shape
census reports only 2 calls, the `.1D` form. `jit_neon_struct` passes 1,749 checks under QEMU, under the JIT and under
`--no-jit`, and 1,581 under `BIFROST_JIT_VERIFY=1 ... no-fault`. Two guest-register divergences that verify mode logs on
the benchmark and on the test appear unchanged with the lane instructions replaced by `ldr q0`/`str q0`, so they are
the harness's, not this op's.

Game: the same Solar Smash scene, 90 s, with `perf record -e ibs_op/cnt_ctl=1,swfilt=1/u -p <pid>` and
`BIFROST_FRAME_TRACE=1`. The helper left the profile — `native_structure` 6.83% → 0.00%, `Memory::check_access`
5.27% → 0.26%, `Memory::read` 0.92% → 0.07% — and so did the block ends it caused: `run_block` 7.12% → 0.40%,
`bind_ibl` 2.10% → 0.11%. The freed share went to SIMD helpers (4.05% → 4.41%), fenv (3.46% → 3.53%), present
(2.95% → 4.55%) and the rest.

Frames over the same 90 s: p50 15.0 ms (was 16.6), p95 34.9 (37.6), p99 39.7 (69.7), max 347 (1,243), over 33 ms
12.0% (10.4%), over 100 ms 18 (43).

Both runs are the same scene: planet Earth with the beam held for the whole window. Total host instructions over
the 90 s fell from 1.187 to 1.099 trillion, 7.5% fewer, while the guest presented 5,011 frames against 4,771 over a
slightly longer window — the extra guest work offsets part of the removal. The thread mix moved the way the change
predicts: UnityMain 20% → 32% of the instructions, the eight job workers 34% → 20%, because the per-particle lane
work on the workers is what got cheap.

Still one run on each side, and GC ran more often in this session (54 events against 38), which moves the frame
tail. Treat the symbol shares and the instruction total as the result and the frame numbers as indicative.

One row moved the other way, and it belongs to this change: `jit_excl_lock_slow`, the slow path of the bucket lock
behind `LDXR`/`STXR`/`STLR`, went from 0.27% to 3.90% of the profile. The same scene for 60 s on the binary from
before the change is the A/B: `native_structure` 7.23% → 0.00%, total host instructions 659 → 568 billion, frames
49.3 → 50.4 a second, p50 16.05 → 15.33 ms. That scene is bound by other work, so 14% fewer instructions bought 2%
more frames. The spin is spread evenly over the eight job workers and UnityMain in both runs, so it is one shared
guest word rather than one thread's trouble, and every thread keeps making progress, so no lock bit is left set.

The shape is measured, not inferred. Eight guest threads incrementing one word with store-exclusive pairs spend 85%
of their instructions in `jit_excl_lock_slow`, at 247 ns an operation against 6.9 ns with no contention and 85 ns at
four threads (probe: N threads, one word, CAS in a loop). A lane copy no longer ends the block, so a worker reaches
the guest's counter sooner and in step with the other seven, and this lock's wait climbs far faster than its arrival
rate; 14x the spin is what that buys. It spends the workers' spare cycles rather than frame time. Which guest word it
is, is not known: the hottest guest block here (`pc=0x9949baf4`, 7,446 JIT samples, body 93%) has the shape of a spin
loop, but the session kept no map dump, so the address has no name.

The two 90 s profiles also counted differently: the saved run sampled every 50,021 instructions, the later one asked
for 4,000 Hz and let the kernel pick the period. Both totals are whole-window sums with no lost samples, but the
denser sampling in the saved run perturbs its frame times a little, so the 17% frame rate gain is an upper bound.

## A native lane ld1/st1 path that read `cpu.v` was wrong (2026-11-28)

Attempted: emit single-structure lane accesses (`ld1 {v0.s}[1]`, 97.8% of the structure helper's calls) in-block as
`SIMD_STRUCT_MEM`, one element inserted with `movd`/`movq` + `pslldq` + `por` and extracted with `psrldq` + `movd`, leaving the
rest of the register to a raw `cpu.v` read-modify-write. `jit_neon_struct` grew lane value cases first (1731 checks, QEMU as the
reference), which caught it.

Result: every lane *load* broke and every lane *store* was correct. The element landed in the right lane, but the lanes the op
did not touch came back zeroed or as unrelated data, and for the 8-byte form the low dword differed between runs
(`69 2e 37 7e` vs `69 2e 7f 7e` for the same case), i.e. uninitialised data rather than a stale architectural value. A full
`vec_cache_writeback_all()` before the read did not change it, so the problem is not the dirty-tracking of one vreg: reading
`cpu.v` and rewriting it is not how a cached block exposes a guest vector. The destination has to be the XMM slot the allocator
holds (`vec_prepare_operands`), with the result left in that slot and marked dirty, and the scratch XMM choices must then avoid
whatever slot it hands out.

The code was reverted; the lane cases and the shape census stayed.

## What still reaches `native_structure` (2026-11-28)

Workload: Solar Smash, 110 s, with `BIFROST_STRUCT_SHAPES`. 591.8M calls to the structure helper. One shape is 97.8% of them: single structure,
one register, lane 1, 32-bit element, 128-bit arrangement — `ld1 {v0.s}[1]` and its store twin — at 578.6M calls. Then `4h` lane 1 (Q=0) 6.13M,
`2s` lane 1 (Q=0) 5.15M, `1d` lane 1 (Q=1) 1.44M, `ld4r` with four registers 184k, and under 150k for every lane-0, 8-bit and 16-bit shape
together.

Each of those calls ends its block, flushes every vector register and goes back through the dispatcher, so the helper's own work is the smaller
half of the cost. The emitter's LD2-LD4/ST2-ST4 path and the guarded `ld1r` path do not cover these; a single-structure lane access needs one
element inserted into (or extracted from) the named lane and the rest of the register left alone. That is what the entry above built; the
replicate loads, `.1D` and lists that wrap past V31 are what still reach the helper.

## Retirement stopped wiping every thread's dispatch cache (2026-11-28)

Workload: Solar Smash on the repo build, two runs of the same scene (85 s and 80 s). With `BIFROST_JIT_DISPATCH_STATS` the dispatch cache
showed 46,128 retirements bumping the global generation in 85 s (`bumps=46128,0,1,0,0`, about 576 a second). Seven threads dispatch, so the
generation moved under nearly every probe: 318,458 wipes in 85 s, 67.5M table probes, and 89% of the misses found an empty set.

Retirement now publishes each victim's pc on a lock-free ring (`note_retired_pc`) and erases the retiring thread's own IBL entry.
`invalidate_dispatch_cache(0)` advances `g_jit_preempt_epoch` only, so it no longer changes `cache_generation_`; the other threads drain the
ring in `sync_dispatch_cache` and erase just those pcs (`ibl_erase`). Reasons 1 and up (replacement, mode changes) still bump the generation
and still drop every cache.

After, same scene, 80 s: `wipes_gen=1`, 4,519,990 table probes (was 67.5M, -93%), 1,673,871 empty-set misses (was 60.7M, -97%), and the share
of wall time in slow dispatches fell from 42% to 3.7%. `run_tests.sh --unit --filter jit --strict` passed 57/57, including
`jit_mt_publication` and `jit_cache_invalidation`.

`Tests/Unit/jit_neon_struct.c` gained LD1/ST1 value coverage (24 shapes, 1723 checks in all), and the same ELF is run under `qemu-aarch64` as
the reference. Three rounds of failures were needed to land it and every one was a bug in the test's model — a store reads register j's lane l
at `j*16 + l*e`, the inverse of a load's packed-memory layout; a store writes only the span; registers past the count must not be compared —
while QEMU, the JIT and the interpreter agreed on each run. QEMU clears the upper half of a 64-bit destination, which is what
`native_structure` does.

## Solar Smash: a Unity game's profile, and what a Carry region would be worth (2026-11-28)

Question: on a real game, is the register traffic across block edges worth a Carry region, and what else is in the profile? Workload: the installed
`com.paradyme.solarsmash`, started on the repo build with
`BIFROST_PROF=1 BIFROST_PC_HIST=1 BIFROST_STATS_PERIOD=60 asgard --emu <repo build> start`, two minutes on one screen (the first minute mostly
loading, the second playing), the window closed at the end. One run, two periodic dumps 60 s apart. `BIFROST_STATS_PERIOD` is what makes an Android
session print anything: `Emulator::run`'s exit path, which dumps the report for a desktop run, never runs when a session is stopped or its window closes.

| SIGPROF samples | 0-60 s | 60-120 s |
|---|---|---|
| JIT | 45.7% | 43.0% |
| dispatch | 29.2% | 33.2% |
| interpreter | 8.4% | 7.8% |
| translate | 4.9% | 3.1% |
| other | 11.8% | 12.9% |

| JIT samples | 0-60 s | 60-120 s |
|---|---|---|
| entry | 22.2% | 23.4% |
| body | 58.0% | 58.3% |
| exit | 9.1% | 8.8% |
| cold and shared stubs | 10.6% | 9.4% |

Body time by operation, second window: guest state moves 30.6%, memory with guards 29.0%, FP and SIMD 17.4%, integer ALU 12.4%, branches 8.7%,
flags 1.7%, helpers 0.2%; 14.1% of body samples are in code with spills or reloads.

Carry's loop report (`[carry]`): 200 hot blocks cover 35.6% of the JIT samples in the first window and 39.4% in the second, of which multi-block
loops are 3.8% then 5.2%, single-block loops (already pinned) 11.1% then 16.2%, and everything else (calls, returns, straight line) 20.7% then
17.9%. The loops it lists: 3 blocks and 68 instructions at 4.7% of the JIT samples with 4 registers and 7 moves per pass; 2 blocks and 19
instructions at 0.3% with 7 registers and 10 moves; 2 blocks and 6 instructions at 0.3% with 4 registers and 6 moves.

Register passing by the end of the run: 296,380 chain edges into the register entry, 72,987 into a partial-entry stub and 218,282 into the plain
entry of a block that has one (50.4% / 12.4% / 37.1%). CoreMark's same stat line, one 30-iteration run on the same build, is 298 / 16 / 179
(60.4% / 3.2% / 36.3%), so the one-third of edges that cannot hand over registers is not a benchmark artifact.

Translation: the first minute compiled 814,497 blocks and reported 12,715.78 ms of it (15.6 us a block, longest 236.1 ms), with 8,099.44 ms waiting
for the compile lock and 62,710 recompiles; the second minute 133,591 blocks in 1,881.08 ms (14.1 us), 979.52 ms of lock wait and 17,368
recompiles. By the end the cache held 839,981 blocks and 6,279,600 guest instructions (65.6 bytes an instruction, 7.5 instructions a block) in
472.5 MiB of its 512 MiB limit (495,452,160 of 536,870,912 bytes, 92.3%), with no generation retired yet, 1,151,445 MT edges, 382,499 side-exit
blocks (45.5%), 9,495 self-loops, 64,407 taken
chain slots, 335,446 blocks profiled for carry follow (67,713 trips, 26,642 branches flipped) and 430.3 MiB of metadata. The syscall histogram is
1,120,220 calls to syscall 4096, the thunk number (31.8% of 3.5 million, 18.7 thousand a second), 919,763 `clock_gettime`, 678,048 `futex`,
201,704 `read`.

What it says:

- Register traffic is 13.8% of CPU samples at block edges (43.0% x 32.2% for entry and exit) and 7.7% in the body (43.0% x 58.3% x 30.6%), 21.5%
  together. The entry share carries the block counters that `BIFROST_STATS_PERIOD` switches on; at the 10.6% of the 2026-10-24 comparison the two
  parts are 8.3% and 7.7%, 16.0% together.
- A Carry region would reach 5.2% of the JIT samples, about 2.2% of CPU, and the one big multi-block loop about 2%. Against that, 37.1% of chain
  edges already fail to hand registers over at all, and matching them is a far smaller change than a region backend.
- Dispatch is the largest slice after the JIT's own code, 33.2%, more than every register idea together. The game also makes 18.7 thousand thunk
  calls a second.
- The code cache is 92.3% full after two minutes of play with nothing retired yet, so the next full cache retranslates the hot set from scratch; it
  is also why 62,710 blocks were recompiled in the first minute with 8.1 s of compile-lock wait inside a 60 s window.

Limits: one run, one screen, and which screen is unknown; the entry share carries the counter overhead; 808 and 1,069 SIGPROF samples were lost;
`perf` call graphs are not available here (`perf_event_paranoid` 2), so nothing is attributed past the emitter's own rows; no frame times were
recorded and the game was not timed. The code-cache and edge numbers printed by two dumps are process totals, while the `compile:` line is per
period.

## Scalar SSA: a fix in input sinking and a cheaper pipeline (2026-11-28)

The scalar SSA pass (`IR/SSA/`) does not run in Lean unless `BIFROST_LEAN_SSA=1`, but its per-block and per-value allocations were still where its time went.
This branch rebuilt those, and fixed two defects found on the way.

- **Wrong value after a slot overwrite.** `lower_ssa` places each entry input's `LOAD_REG` at its first use in the entry block. The check that keeps it ahead of a
  `STORE_REG` to the same architectural slot indexed the array by `SSAVariable` (`SSA_GPR + slot`, so `0x10000` and up) while the array is indexed by dense
  `SSAValue`, so the check could never match. A `LOAD_REG` that copy propagation removed, whose input was then read after the block had overwritten that guest
  register, loaded the overwritten value: a silent miscompilation in any block that used both. The first store to each of the 64 architectural slots is now
  tracked separately. `Tests/Host/ir_ssa.cpp` sinks an input past a store to its own slot and compares execution with the oracle; a build without the fix fails it.
- `optimize_ir_ssa` did not pass its `check` argument to `build_ssa` and `lower_ssa`, so asking for no validation still validated twice.
- A `constants[]` reference left over from the rename to `constant_value[]` did not compile.

What the pass no longer does per block or per value:

- `dominators` gets reverse postorder and reachability from one traversal (it ran a BFS first, then walked the same graph again).
- The builder's current-definition-per-block map is one open-addressing table for the whole graph, keyed by block and variable, instead of a
  `std::unordered_map` per block. Sealing finds a block's unsealed phis by their empty input list, so the per-block `incomplete` lists are gone, and a duplicate
  successor is rejected with a stamp array instead of a `std::set` per block.
- `validate_ssa` compares each block's predecessors against the successor list through a counting sort of the edges and stamp arrays, instead of scanning every
  block for each block and allocating a `std::set` per block and per phi.
- `optimize_ssa` propagates `MOV` copies in one pass before the phi fixed point (a copy does not change when a phi collapses, and `resolve` follows the chain), so
  that loop no longer walks every instruction in the graph per collapse. Dead-code marking records each live value's definition site and reads its operands in
  place, instead of keeping a `std::vector<SSAValue>` of dependencies per value.
- `lower_ssa` keeps pending entry loads as stably sorted `(position, instruction)` pairs rather than a vector per entry instruction. Edge copies are emitted
  without a temporary when no copy writes a register another reads (the cyclic case keeps the save-all-then-assign form), and a constant whose every reader
  takes a rematerialized copy is no longer emitted.

Pass-level time, five alternating pairs of runs, a throwaway harness outside the repository (`build_ssa` + `optimize_ssa` + `lower_ssa`, and
`optimize_ir_ssa`, `-O3`, `check = false`):

| Workload (mean of five alternating pairs) | Before (`d1c19701`) | Now |
|---|---|---|
| 48-instruction straight-line block through `optimize_ir_ssa` | 8.53 us | 5.42 us |
| 4-block, 12-instruction diamond through build + optimize + lower | 4.52 us | 2.86 us |

That is 36.4% and 36.7% less.

**Not done:** a separate single-block optimizer, which would skip SSA for straight-line blocks entirely. It cannot show a guest gain while Lean runs this pass
only behind `BIFROST_LEAN_SSA=1`, and running it on every block was already measured at 34% of translation time (2026-11-23, below). It is worth writing only if
Lean gives the pass a job again.

Checked: `make test-ir-ssa` (22,097 checks), and the same test under `-fsanitize=address,undefined`. `run_tests.sh --unit` with `BIFROST_LEAN_SSA=1`: 225 of 225.
Six of those tests fail the same way under `BIFROST_JIT_VERIFY=1` with and without the pass on this machine (`jit_neon_struct`, `jit_disk_cache`,
`jit_native_libc`, `jit_side_exit`, `jit_reg_pass`, `jit_carry_follow`), so the pass was also run without verify; with verify on, the other 49 JIT tests compared
their SSA-optimized blocks with the interpreter and matched.

Not measured: guest translation time (`[JIT] compile:`). The pass is off in Lean by default, and the ART bootstrap that measured it in 2026-11-23 was not set up
for this change; the table above is the pass alone. Not tested: `SSAPhiLowering::ArchitecturalState` and multi-block `build_ssa`/`lower_ssa` outside the host
test (nothing else calls them yet), and any game or Android app.
## Sparse host tables opt out of transparent huge pages (2026-11-27)

The fault-site table, `PcFilter`, the guest page-flag mirror and the decode cache now call `host_pages_no_huge()`
(`Source/System/Core/HostPagePolicy.hpp`) right after mapping. Before, only the decode cache did; the others followed the host's
`/sys/kernel/mm/transparent_hugepage/enabled`, so with `always` the first touch of a 4 KiB page could commit 2 MiB. The fault
table reserves 1 MiB of slots per 256 KiB code chunk (2 GiB at the default 512 MiB budget), and the page-flag mirror is one byte
per guest page (16 GiB of address space for a 64 TiB window), so both are sparse. Guest storage and the JIT code buffer keep the
host's setting: they are dense, and huge pages help there.

Ryzen 5800X3D, THP `[always]`, no `PR_SET_THP_DISABLE`:

- **Control**, a 2 GiB `MAP_NORESERVE` anonymous mapping with one byte written per MiB: without advice `Rss 2,097,152 kB`,
  `AnonHugePages 2,097,152 kB`; with `host_pages_no_huge()` `Rss 8,192 kB`, `AnonHugePages 0`, `VmFlags` has `nh`.
- **Emulator**, `toybox sleep 5`: the 2 GiB fault table read `Rss 120 kB`, `AnonHugePages 0`, `nh`; the 16 GiB page-flag mirror
  `Rss 32 kB`, `AnonHugePages 0`, `nh`; the 512 MiB code buffer `AnonHugePages 2,048 kB` and no `nh`, unchanged.
- **Solar Smash with ads**: peak about 9 GB before the change, 4 to 5 GB after (5 GB with ads).
- **Epic Battle Simulator**: about 6 GB before, 3.5 GB after. Other games were not measured.

Not changed: guest memory and the code buffer keep THP. A host that wants no huge pages at all can still set the system to
`madvise`; the emulator no longer depends on it for these tables.

## Several threads translate at once (2026-11-25)

MT compiles no longer wait for each other ([guide](../JIT.md#several-compilers-at-once)). Ryzen 5800X3D; a Debian VM and browsers were open.

- **Translate-only guest test** (throwaway: N threads, each calling 200,000/N distinct generated functions once, about 500,000 blocks). Wall time, median of seven alternating
  runs, governor on `performance`, same checksums. *Before* is `62007bdf`, *parallel* the first working version of the same day, *now* the committed one:

  | Threads | Before | Parallel | Now |
  |---|---|---|---|
  | 1 | 2.488 s | 2.421 s | 2.088 s |
  | 2 | 3.533 s | 1.348 s | 1.093 s |
  | 4 | 3.711 s | 0.862 s | 0.594 s |
  | 8 | 3.994 s | 0.723 s | 0.392 s |
  | 16 | 4.139 s | 0.968 s | 0.406 s |

- **What the second half did**, at eight threads (cycles per published block from a lap build; each step alternated with the one before it):
  a compile took the shared lock 6.6 times at 1,300 to 3,300 cycles each, waited 10,800 for the exclusive lock and held it for about 2,700. `PcFilter`
  (no lock for a pc that has no block) and a thread keeping its compiler: 0.69 to 0.50 s. `CodeIndex`, the map node and the caller's copy made before the lock: 4%. Edge-target
  records found under a shard lock before the table lock (the last shared read, 4,200 cycles, gone; the lock is now held for about 1,470): 0.50 to 0.40 s. Scratch that keeps its
  memory (about 30 heap allocations and a 16 KB clear per block before): 10% on one thread. Lock functions went from about 41% of the CPU cycles at eight threads to about 11%.
- **Sixteen threads** waited for the default eight compilers (0.65 s); with the cap at 16 they take 0.38 s. A compiler costs 86 KB and its scratch, with no
  visible change in peak memory. **Rejected:** spinning for a free compiler (four compilers for eight threads 0.98 to 0.88 s, but 16 for 32 threads 0.57 to 0.65 s).
- **ART start-up** (`bifrost-art Bootstrap`, seven alternating runs, all pass): 5.06 to 4.56 G cycles (-9.9%), 8.29 to 7.72 G instructions, 674 to 590 ms translating
  (10.3 to 9.0 us a block; with Carry off 4.8 us), 43 to 0.25 ms of contended lock wait. The first parallel version alone changed none of these but the lock wait.
- **Memory.** The JIT's metadata for the translate-only test is 247 MiB instead of 369 MiB, mostly because MT side exits need no stub entries.
- **Why eight threads waited.** Per publication at eight threads: 113,553 cycles waiting for the exclusive lock and about 7,600 holding it (edge index 2,608, side-exit
  stubs 1,874, code granules 1,110, block entry 680); 10 of about 30 thread-seconds were CPU. A compile also took the shared lock once per guest
  instruction, and every MT dispatch of a block without a chain target tried the exclusive one. The spin was tried and dropped earlier that day when
  one compile ran at a time (the lock was then held for a whole compile).
- **Growth pauses.** Publications over 0.5 ms with the old containers: 26 ms at 351k blocks (`blocks_` rehash), pairs of 12 ms at 259k and 24 to 28 ms at 527k (the two edge
  maps), 6 ms at 192k (a `std::vector` copy), 262 ms at 2.9M. With `Sharded` and `SegmentedArray` the worst at 351k is under 1 ms; in a standalone
  model with staggered growth the worst insert is 1.2 ms (50 ms) and the worst 2,000 inserts 3.5 ms (50 ms). Sharding by address instead of by page
  cost 11% of translation time (cache misses).
- **Crashes found.** Built with 32 KiB chunks. (1) A compile that overflowed its chunk left register mappings the retry trusted: guest SIGSEGV at exit, 28 of 400
  runs, 24 of 400 with only the rewind fix, 0 of 400 with the mappings cleared. (2) A fault site registered at exactly the lease's end went into
  the next chunk's table: host SIGSEGV 3 of 150 runs, 0 of 300 after. (3) By reading: a rewind could drop the next chunk's sites, an exactly full chunk counted as a full cache, and
  threads could take the serialized path while the first was still setting up the compilers.
- **CoreMark** of the first parallel version (Carry on, alternating, CRCs equal): one pinned thread, five runs, median 18,579 old and 18,503 new (ranges overlap).
  Two, four and eight threads, three runs: no difference.

Checks: `jit_mt_compile` built with 32 KiB chunks, about 1,700 runs: 2, 8, 16 and 32 threads, 1 to 3 compilers, Carry off, no chaining, ordinary frames, no register passing, and 1, 4 and
16 MiB code caches, all without a failure. One of 40 runs with per-thread JITs (`BIFROST_NO_SHARED_JIT=1`) timed out after 60 s and left no evidence; 620 runs
each of that mode on the old and on the new build did not repeat it, so its cause is unknown. `make verify` (112 differential fixtures, 16 threaded oracles) and 64 JIT tests pass.
`test_fork_lock_contention` times out on the old build too. Traced: the fork cannot get the guest memory index lock while two threads map and unmap memory (43,978 and
43,644 failed tries on the old and new build, 3 and 0 on the JIT's locks), which is not the JIT's. Not measured: a game, other CPUs.

## CoreMark, native and multithreaded (2026-11-25)

The figures of [PERFORMANCE.md](../../../../Docs/Development/PERFORMANCE.md). CoreMark v1.01, `-O2 -DPERFORMANCE_RUN=1 -DUSE_PTHREAD -DMULTITHREAD=N`, seeds `0x0 0x0 0x66`: native with gcc 16.2.1
(no `-march`), the guest with gcc 11.2.1 (musl, static). Correction (2026-11-29): `Tests/Unit/coremark.elf` reports GCC 15.2.0 and `-O2 -static -O3
-DPERFORMANCE_RUN=1 -lrt` itself. Native built with exactly those flags (gcc 16.2.1, static) ran 37,485 / 38,157 / 38,458 it/s pinned (400,000
iterations, CRC 0x65c5), the same range, so the comparison stands. The compilers differ by several versions, so part of the gap to native is theirs. 400,000 iterations native, 200,000
for bifrost-emu, 100,000 for QEMU 11.1.3, at least ten seconds each, three interleaved rounds. "Correct operation validated" every time, and one `crcfinal` per count (0x65c5, 0x4983, 0xd340). Ryzen 7 5800X3D,
governor and energy preference on `performance`; one thread pinned to core 5, the others not pinned. The shipped SDL/GL build for rc.1 (its sources before the version bump), a headless build of the tag for beta.3.

| | 1 | 2 | 4 | 8 | 16 threads |
|---|---|---|---|---|---|
| Native | 38,414 / 38,677 / 38,647 | 77,213 / 75,923 / 76,967 | 152,135 / 149,017 / 151,774 | 293,902 / 297,122 / 298,842 | 405,860 / 398,878 / 404,756 |
| rc.1 | 18,699 / 19,133 / 19,194 | 34,916 / 34,011 / 34,971 | 65,237 / 68,476 / 68,021 | 128,020 / 130,007 / 130,018 | 135,438 / 138,642 / 136,246 |
| QEMU | 7,571 / 7,648 / 7,784 | 16,145 / 15,586 / 16,071 | 31,713 / 31,969 / 31,479 | 60,487 / 61,553 / 61,101 | 63,748 / 67,542 / 67,004 |
| beta.3 | 14,543 / 14,898 / 15,277 | | | 99,881 / 102,531 / 102,191 | |

The first round was the slowest for nearly every emulated row (documents were being edited meanwhile); medians are used. QEMU's one-thread row is below half of its two-thread row, which is
not explained. `bench_*`: four rounds, the first discarded: fib 6.806 s and 0.064 s, memcpy 201 and 12,071 MiB/s, qsort 4.305 s and 0.071 s, matrix 13.2 and 1,091 MFLOPS, `bench_mips`
15.013 s and 0.180 s of wall time. The page used to say the JIT uses AVX-512, SHA-NI and BMI; its code generators emit none of them, so the sentence is corrected.

## Translation in several threads, measured (2026-11-25)

Question: is translation time worth hunting? Nothing in the JIT's code generation changed; the waiting report of `BIFROST_PROF` gained
translating and waiting per thread (`wait_prof_note_translation`).

- **Repeats.** ART JNI bootstrap (window-free, Carry on): 65,334 blocks translated, 33,929 alive at the end. The guest's own code
  changes retire 285; the table purge in `enter_multithreaded` drops the rest (45,364 blocks). 11,617 of those are translated again
  and 2,470 others are (Carry's flips, unmaps): 14,087 recompiles, the others never run again. A throwaway build that starts an Android
  process in MT mode (no purge) has 2,551 recompiles, 552 ms of compile time against 684 and 16% less code, but the same wall time (1.289 s against
  1.294 s, six alternating runs) and 4% less user time, so it was not kept.
- **Games recompile almost nothing.** Counters from saved logs, first report interval: SpongeBob loading (2026-11-24, two sessions)
  774,150 and 1,014,199 blocks, 1.6% and 1.9% recompiles, 8.0 and 8.3 s compile, **13.5 and 16.4 s of lock wait**, longest compile 77 and 74 ms; Battle
  Cats (2026-10-24, older code, three sessions) 590k to 675k blocks, about 3%, 9.6 to 10.0 s, 11.8 to 13.2 s of wait. Both are sums over threads, and
  the wait is wall time, not CPU.
- **Why threads wait.** MT compiles are serialized by `compile_mutex_`. A guest test (throwaway: N threads, each calling 80,000/N distinct
  generated functions once, about 200k blocks) takes 1.0 s with one thread (ST) and 1.37, 1.46 and 1.52 s with 2, 4 and 8, for 1.0 to 1.1 s of
  compiling. With 8 threads: compiling 1.19 s, publishing 0.19 s, mutex wait 10.8 s, shared and exclusive table waits 6 ms each. Only 700 to
  5,900 acquisitions are contended, about 2 ms each: `std::mutex` is not fair and the thread that releases it takes it again.
  Spinning before sleeping gave 6 to 15% at 2 and 4 threads, 4 to 8% at 8, for more CPU, and was not kept. 8 to 10 compiles or publications take over 2 ms (74 to 91 ms
  together); growth of the `unordered_map` tables is the suspect, not shown.
- **Ceiling of compiling in parallel.** The same guest test under `BIFROST_NO_SHARED_JIT=1` (a JIT per thread, no sharing), three runs each, same checksums:
  2, 4 and 8 threads take 0.54-0.57, 0.26-0.27 and 0.14 s against 1.31-1.39, 1.41-1.48 and 1.51-1.61 s shared (Carry on; off is alike). The test is the best case: every
  thread runs its own code and nothing else. One thread takes 1.86-1.92 s against 0.95-1.00 in that mode, which is not explained.
- **Not known:** which threads of a game wait. A UnityMain that translates its own code gains nothing from compiling in parallel; one that
  waits behind ART's verifier does. Dispatch in the SIGPROF split also holds syscalls, helpers and thunks, so it is not the dispatcher's cost.

Checks: `test_wait_profile.sh` (JIT and `--no-jit`), the guest test's report, and its wall time with and without the change (no difference).

## Carry on by default (2026-11-25)

The maintainer decided it. `BIFROST_CARRY` unset or anything but `0` is on (before, any value turned it on and unset was off), an app's
`jit_carry` setting has `off`, and the tests that meant "Lean" by leaving the variable unset now set it to 0. No emitter changed.

On against off at the same build, Ryzen 5800X3D, one pinned core. CoreMark at 16 placements: cycles median -10.3% (better at 16 of 16), instructions
-4.9%. Programs, median of three at one placement (see the placement warning below): md5sum -10.3% cycles, grep -9.5%, gzip -5.7%, awk and bzip2 -2.1%,
sha256sum -0.4%, sort 0, zstd +1.4%, outputs identical. ART JNI bootstrap (four runs each): 5.48-5.65 G cycles against 4.47-4.69 (+21% median),
8.28 G instructions against 7.27 (+14%), translation 722-859 ms against 558-674 (about +28%), generated code 34.8 MB against 28.0 (+24%).

Not measured: a game, several threads translating, memory at a 512 MiB cache limit, other CPUs, the persistent cache (code it stores is
translated without Carry). `make verify`, 144 JIT-related tests (one, `jit_mt_publication`, timed out while it rebuilt the library and passes
alone) and the settings test pass. The random-loop comparison with QEMU had run with Carry on, one and two threads, before this.

## Pins read and written without copies (2026-11-25)

Found by joining IBS op samples of CoreMark to the live translations: 57% of the executed generated-code ops are in single-block self-loops, and in those
loops 47.6k ops per iteration copied a pin to a scratch register to read it, 18.9k moved a result into a pin, 46.8k stored a guest register and 31.4k
loaded one (of 743k in all). Read-only analysis first, no change to the pass order.

Changes (guide: [Loop pins](../JIT.md#loop-pins)): `scan_pin_reads` (readers name the pinned register), `scan_pin_dests` (results and loads go straight
into the pin, `finish_pin_dest` corrects an emitter that chose another register), written-first registers may be pinned, and the pressure estimate in
`select_arch_pins` no longer counts pin copies, constants or operands that die in the op, and counts a guarded access's scratch registers instead.
The fourth pin (R15) had stayed empty in the hot matrix loops. A loop head `ldr x0, [x0]` is now `mov r12, [r10+r12]`.

The figures compare the build before both changes of this day with the one after, so they include the NZCV fix below (+1.3% instructions on its own). CoreMark, one pinned core, governor `performance`, no
other load, identical CRC. Instructions: -6.7% default, -7.6% `BIFROST_CARRY=1`. Cycles at 16 placements of the generated code (a throwaway `int3` pad
ahead of the cold stubs, not committed): median -2.0% default (better at 11 of 16), -3.5% Carry (16 of 16). 200,000 iterations, alternating, native
37.9-38.4k it/s: Carry 19.1-19.7k before, 19.6-20.3k after. Other programs, instructions: busybox gzip -1.5%, sha256sum -2.0%, bzip2 -2.0%, sort -2.1%,
zstd -1.7%, md5sum 0, ART bootstrap -0.5% (translation time no worse), `bench_mips` -28% (cycles -0.1%). Same output everywhere.

Placement is the bigger effect: a bzip2 slice spans 7.08-8.29 G cycles on the old build by placement alone, and one run per build showed +6% on the new one.
At 16 placements the medians are 7.296 and 7.294 G. A native loop whose body crosses a 64-byte line takes one more cycle per iteration on this Zen 3
(1.2 against 2.0), and nothing aligns loop bodies here. Do not judge a JIT change by cycles at one placement.

Checked: a throwaway generator of random self-loops (ALU, bitfield, flags, conditional select, every load and store width, pairs, post-index, early exits,
faults in the middle) against QEMU in default, Carry, ordinary frames, pin passes off, forwarding on and with a second thread: 600 seeds of 400 loops, no
mismatch. The generator was first blind to old values read after a rewrite (0 of 1,200 loops on a build without the write check); with more moves and
fewer registers it found 69 of 1,600 on that build. `make verify`, 136 JIT-related tests, ART bootstrap 12 runs. Deliberate breaks caught by
`jit_pin_inplace`: no write check, variable shift count from a pin, `subs` into x0 taken as a compare, no `finish_pin_dest`.

Not done or not tested: RSI and RDI as more pins (the matrix loop still reloads three invariants and stores one temporary), games, other CPUs, AVX-512
hosts. Two bugs were found and not fixed: a fault in a `subs; b.cond` loop shows stale NZCV in the signal frame (known, guide), and a guest process hangs in
`exit_group` while another thread is in `pause()` (interpreter too, not a JIT matter; [roadmap](../../../../Docs/archive/roadmap-2026-12-29.md#linux-games)).

## NZCV at a cbz/tbz exit that precedes the loop's first flag setter (2026-11-25)

A self-loop whose only flag use is its own compare skips the NZCV store on the back edge, because the next iteration sets the flags before it reads
them. Since loops with `cbz`/`tbz` exits became one block, such an exit can come before that first setter, and the code it goes to saw the flags of some
earlier store instead of the last iteration's compare (`ldr; cbz out; eor; cmp; b.ne`, then `mrs nzcv` at `out`). Found by the random-loop comparison with
QEMU (5 of 16,000 loops, every mode, also on the build before); the interpreter was right. `flags_loop_carried_` now counts a mid-block exit that
precedes the first flag setter as a reader unless `exit_flags_dead` proves its target overwrites the flags. CoreMark: +1.3% host instructions, cycles
inside run noise. `jit_side_exit` (`carried_flags`, `carried_flags_bit`) covers it: 30 failures on the build before, and it passes with
`BIFROST_NO_SIDE_EXIT=1` there.

## Narrowing in the vector cache, one-store half results and forwarding across LL/SC (2026-11-24)

Found by reading the hottest generated code of a 4 minute SpongeBob run (loading and ad start-up only, `BIFROST_PROF=1 BIFROST_PC_HIST=1 BIFROST_CARRY=1`,
`perf record -F 1999` for host pcs, gdb attached through ptrace to disassemble the hottest 256-byte regions; the profile was flat, the hottest guest block
2.3% of JIT samples). Three patterns in the hottest blocks:

1. **Two 8-byte stores, one 16-byte reload.** A narrowing op (`XTN` family) wrote `movsd [lo]` and, for the zero upper half, `pxor; movsd [hi]`; the
   next vector read of that register was a 16-byte `movups`, which cannot be forwarded from two stores. `SIMD_XTN` was also not in
   `vec_inst_operands`, so any block holding one had that op as a cache boundary (everything written back, the cache dropped).
2. **`sp` reloaded after every access.** In a frame prologue every `stp` re-read `[rbx+0x100]` although the previous instruction had just stored it.
   Cause: `optimize_ir` switched register forwarding off for the whole block if it held an `ATOMIC`, `LDXR/STXR/STLR_FAST` (an `ldar` is
   `LDXR_FAST`), `SIMD_NATIVE_STRUCT` or any `SIMD_NATIVE_EXTRA`. Reproduced with a guest fixture: the same prologue forwards `sp` without an `ldar`
   and reloads it with one.
3. Not changed: the `lock not [cpu+0x10d8]` that an acquire load costs in that block (a memory-ordering choice), a NaN check after every scalar FP
   divide (relaxing NaN semantics is the maintainer's decision), and one bounds guard per spilled register (31% of body time is memory with guards).

Changes. `SIMD_XTN` reads Vn (and Vd for the `*2` forms), writes Vd and uses `load_vec`/`store_vec`, so the cache keeps the result in an XMM; the forms
the emitter sends to the interpreter (64-bit-source saturating forms, the SSE4.1 forms without SSE4.1) stay boundaries (`simd_xtn_inline`). `store_vec`
with Q=0 on the uncached path is `movq xmm, xmm` (zeroes bits 127:64) and one `movups` store instead of `movsd; pxor; movsd` (every caller ends its
handler after the store, so the XMM's upper half is dead). The `*2` forms update a pinned register in place with one `punpcklqdq`. The block-wide
forwarding veto is now only for `ATOMIC` (LSE: CAS reads its expected value from `cpu.regs` directly); LL/SC and native SIMD ops are already
barriers inside the pass (caches cleared, pending dead stores flushed).

Measured, `perf stat` user events, one pinned core, 5 alternating runs each way, a micro workload that is the two patterns (two `xtn`, `str s`, and a
five-`stp` frame around an `ldar`, 6 M iterations): host instructions 1.5435 G -> 1.4293 G (-7.4%), cycles median 792 M -> 516 M (-35%; individual runs 477-527 M
new, 772-811 M old). With `BIFROST_CARRY=1`: instructions 1.5422 G -> 1.4400 G (-6.6%); cycles scatter widely (476-995 M new, 766-996 M old) so no cycle
figure is claimed. Controls: CoreMark 369.362 G instructions in both builds (cycles inside run noise, CRC validated), `bench_matrix` and
`bench_doom_vector_fp` within noise. The micro workload is built from the patterns, so the cycle gain is an upper bound for real code.

Checked: `make verify` (112 differential fixtures, 15 threaded oracle runs), 260 tests of `run_tests.sh --filter 'jit|atomic|llsc|ldxr|ldaxr|stxr|lse|cas|mutex|thread|futex|simd|neon|fp_|vec|signal|sig'`,
a 48-form XTN/SQXTN/UQXTN/SQXTUN differential against `qemu-aarch64` (identical output, FPSR.QC included), and the `jit_neon_xtn` all-forms test (now in
`run_tests.sh`; it was built but never run). `jit_llsc_native` gained the registers-across-exclusives check; its existing ABA-stack check fails under QEMU
(also on the unmodified file), so QEMU is the oracle only for the new check. A cached `XTN` was confirmed by reading the generated code of a loop
(`pand; packuswb; punpcklqdq`, no state-slot access).

Not measured: any game (this run only loaded), and the `fp_zero_hi` pair for scalar FP results, which also leaves two 8-byte stores in front of a
possible 16-byte reload (`mov qword [hi], 0` was slower there in [an earlier test](#scalar-fp-loads-into-cached-xmms-and-cheaper-scalar-results-2026-11-10); not retried).

## CoreMark with Carry on: the bottleneck is still guest state traffic (2026-11-24)

Where CoreMark's time goes with `BIFROST_CARRY=1` (register passing and the exit work in), and what the guest state moves touch. Method: 200,000
iterations, one pinned core, governor `performance`, `BIFROST_PROF=1` alone (no instruction counters), three alternating runs each way; `perf stat`
and `-v` on separate runs. Sampling is 100 Hz, about 1,000 samples per 10 s run.

Rates: 19,644 iterations/s with Carry on (19,644, 19,631, 19,658) against 17,817 off (18,008, 17,754, 17,688), +10.3%. `perf stat`: 45.12 G cycles
against 50.55 G (-10.7%), 172.65 G host instructions against 179.82 G (-4.0%), 29.10 G branches against 34.52 G (-15.7%); IPC 3.83 against 3.56.
62.08 G guest instructions (310k per iteration), 1,004 blocks, 8.0 guest instructions per block execution.

Sections with Carry on: entry 5.8%, body 88.6%, exit 3.9%, cold 1.6%. Body by operation, Carry on / off:

| body operation | on | off |
|---|---|---|
| guest state moves | 42.2% | 37.0% |
| memory (with guards) | 20.0% | 15.9% |
| integer ALU | 18.0% | 17.2% |
| branches | 12.6% | 17.8% |
| flag setting | 6.7% | 11.7% |
| in code with spills or reloads | 1.4% | 0.8% |

As a share of all JIT samples with Carry on: guest state moves 37%, memory 18%, ALU 16%, branches 11%, flags 6%. Carry cuts branches and flag stores
(the exit work in the next section) but leaves the state traffic; the smaller parts' shares rise because the rest shrank. Set against the
40.6/17.2/10.8/4.3 profile that prompted that section, the shares match within sampling noise apart from flag setting, which fell from 10.8% to
6.7%, the change that section made.

Entry is register passing, not the follow profile: with `BIFROST_NO_REG_PASS=1` entry is 1.4%, with `BIFROST_NO_CARRY_FOLLOW=1` it is 4.8 to 5.0%.
Small blocks pay most: three hot blocks (39, 32 and 31 samples) are 25.0 to 41.9% entry.

The moves are not a cache problem: `perf stat` counts 67.2 G L1 loads and 29.7 M L1 load misses (0.04%), 5.3 M last-level misses (1.9% of 279 M
references), IPC 3.83. It is the count of load/store uops, one host load or store per guest register read or write at a block edge (the earlier
simulation's 0.93 per guest instruction, not re-measured), not misses on the 808 bytes they touch.

That memory: a `CPU` is 4,352 bytes; the architectural state generated code addresses is the first 808 — `regs[32]` at 0 (`regs[31]`, XZR, stays
zero), `sp` 256, `pc` 264, `nzcv_host` 272, `v[32]` 288, `fpcr`/`fpsr` 800/804, `tpidr_el0` at 808. RBX is `CPU*` and every access is
`mov r64,[rbx+disp32]` or `mov [rbx+disp32],r64` (`emit_load_arm`/`emit_store_arm`, `REGS_OFF = 0`). CoreMark runs one vCPU: 13 cache lines of
state; the rest of the struct is host bookkeeping.

Loop split (`BIFROST_PC_HIST=1`; that run overlapped another job, so its rate is invalid but its CPU-time shares are not): 38.6% of samples in
single-block loops already pinned, 11.3% in loops of several blocks, 50.1% elsewhere. More loop residency reaches 11%; the other half is the
block-edge traffic register passing does not remove.

Not checked: a game, threads, other hosts, the persistent cache. Sampling puts ±1 to 2 points on the smaller buckets, and the `perf` figures are
one run each. `-v` adds about 15%, so its rate (8,524) is not one.

## Carry: flag stores at exits, covered guards across exits, the hot side of an exit (2026-11-24)

Three changes to Carry's mid-block exits (design in `Docs/Development/JIT.md`, "Following the hot side of an exit"), asked for after a profile of CoreMark under
`BIFROST_CARRY=1` put guest state moves at 40.6% of body time, memory with guards at 17.2%, flag setting at 10.8% and the entry code at 4.3%.

CoreMark, 20,000 iterations, one pinned core, host instructions (deterministic to four digits), `BIFROST_CARRY=1`:

- Skipping the NZCV commit at `cbz`/`tbz` exits when the exit and the code after the branch both overwrite the flags first (the `BRCOND` path did;
  the mid-block forms always committed) and at `b.cond` exit tails when their own target does: 17.585 G to 17.453 G (-0.75%).
- The guard-cover scan stepping over mid-block exits: 17.453 G to 17.442 G (-0.06%).
- Following the hot side: 17.442 G to 17.415 G (-0.15%) on CoreMark, and -21.9% (232.5 M to 181.7 M) with identical results on a loop whose forward
  `cbnz` is always taken, 0.0% when it never is. 33 branches are flipped on CoreMark.

Why following gains so little on CoreMark is not established. A counting build (temporary, not kept) said exits are taken in 35.5% of their evaluations there,
and 75% of the taken ones sit on exits taken more than half the time (the ART bootstrap: 21.3% and 85%), which is room for a few percent. Nearly every
block with exits has a flip candidate (333 blocks profiled, against 320 blocks with exits in the counting build) and 33 branches flipped, so it is not that
the candidates are missing. Untested guesses: the flipped branches' targets are often the heads of pinned loops or joins that still end in an exit of
their own, and a retranslated block disturbs the register-passing layouts around it (below).

Things that went wrong on the way, each of which would have been invisible in a benchmark that only counted instructions:

- Retiring a block erases `back_refs_[pc]`, so after its retranslation no predecessor was chained into it again and every edge went through the
  dispatcher (CoreMark at a third of its speed, 30% of samples in the dispatcher). The trip keeps the list across the retire.
- The same retranslation, with no flip at all, cost 1.1% more host instructions: translated later, a block stops at the blocks that exist by then
  (formation splits at known entries), so it comes out shorter than the first translation. A block translated again after its profile now goes on through
  known blocks (`merge_known`); with that the profile alone is 0.2% better than without, and the flips on top of it are the figure above.
- Register passing's layouts depend on the order blocks are translated in; a retranslated block leaves a predecessor's layout stale, so more edges
  enter the plain entry. It eats into the 0.15% and is not solved.
- The new fixture failed one run in two with Carry off as well: its four threads refilled one static pattern array. It is a per-thread array now.

- A flipped block that reached the two-call limit returned to the address of its own last call: the loop left before `cur_pc` moved past the call,
  and a non-contiguous block takes its next pc from `cur_pc`, so the call ran twice. It showed only in the ordinary frame layout (chain-skip
  frames do not run calls inline), and in `jit_side_exit` only with threads (probably because which blocks have flipped by then depends on the threads; not
  checked). Found by forcing every flip on the first translation (temporary switch, not kept), bisecting by flip count (the 29th flip
  broke a single-threaded program that walks `__init_array`), and reading the block's code: its end set `pc = 0x4004f0`, the `blr`, where
  `0x4004f4` belonged. `jit_carry_follow` has a loop with a call before the branch and one at its target; without the fix its `bias_calls` checks fail for patterns 0, 2, 3 and 4.

Profile cost: a 1,024-entry window of `movabs; sub; jle` at the entry of a block that has Carry exits, a 64-byte profile for each such block, and one
more translation for each that reaches the window (82 blocks of 322 on CoreMark; 88 trips and 33 flips in the final CoreMark run). The Android runtime's
start-up (`test_android_jni.py`, JIT compile line, three runs each): 62.5k blocks and 11.8k recompiles in 609 to 624 ms with `BIFROST_NO_CARRY_FOLLOW=1`, 65.3k and
14.1k in 680 to 687 ms with it on (about +11%, 24.3k blocks profiled, 2,470 trips, 920 flips); with Carry off, 92.4k blocks in 512 ms. CoreMark, five alternating
pairs: 17.442 G to 17.415 G host instructions, cycles 4.723 G to 4.611 G on average (noisy: the best of five was 4.542 G and 4.503 G). Not measured: a game.

Checked: `jit_carry_follow` (new: three branch kinds, a flag shape and a call shape over patterns that flip a branch and flip it back, on one thread and four) and
`jit_side_exit` (new `flag_live`, `flag_dead`, `cover_exit`) pass with and without the feature; the 58 tests of `run_tests.sh --filter 'jit|reg_pass|carry_follow|side_exit' --strict --quick`
pass with and without `BIFROST_CARRY=1`, and `verify_jit.sh` (112 differential fixtures, 15 threaded oracle runs) passes both ways. The toybox, real-world
and dynamic-link tests pass with Carry on (88 of 89 in the default frame layout; the failure is `test_dyn_thunk_stub`, which needs GL, in the headless side
build). In the ordinary frame layout `test_dyn_system` fails with Carry off as well, and on the root build; not investigated. The compare-and-trap build ran the
JIT tests, toybox, real-world and integration tests before the hot-side change, not after it.

## Register passing: partial entries and pass-through (2026-11-24)

The two things the first register-passing write-up (below) left undone: an edge that covers only some of a successor's entry registers, and a
register that neither block of an edge touches. Both are in; partial entries are on, pass-through is opt-in (`BIFROST_REG_PASS_THROUGH=1`) because it
measured as a loss.

Partial entries: the successor emits, at compile time, one stub for each different set of entry registers its translated predecessors lack (at most four).
A stub loads those from `cpu.regs[]` and jumps into the register entry; an edge takes the stub that loads the fewest registers and covers what it lacks.
Stubs at compile time, not at patch time, so no patch site (single-thread slots, MT cells, the dispatcher's back-reference patch) has to append to the
code buffer under whichever lock it holds. On CoreMark 12 to 21 edges use one (of about 430), so the instruction count does not move: 17.5846 G with and without.

Pass-through: up to two registers the block never touches are loaded at its entry and kept to the exit, taken first from what its translated successors
read first and then from what its predecessors hold. CoreMark, 20,000 iterations, one pinned core, five alternating rounds of four variants, host
instructions: registers only (the previous commit) 17.5846 G; with partial entries 17.5846 G; with pass-through 17.6611 G (+0.43%); the loose form
(any register one predecessor holds) was 17.7637 G (+1.0%) and the successor-driven form alone +0.06%. Cycles best of five: off 4.698 G, registers
only 4.479 G, partial 4.554 G, pass-through 4.533 G (the spread between runs of one variant is about 0.15 G, so only the instruction counts are
trusted). A guess pays on every edge that lacks the register (a stub or plain entry loads something the block never reads) and widens the entry
layout so later predecessors miss it; it wins only when a later block reads the register on every path.

Why there is little left to win here: `BIFROST_PROF` on CoreMark puts the entry code at 2 to 6% of the JIT samples with register passing, against a body
whose "guest state moves" are 46% of its time, and CoreMark's hot code is loops, whose pins preload once per loop entry and which register passing does
not touch. The loads at block entry were never the largest part; the stores after each guest write are, and deferring them was tried (see the Carry
formation entry) and lost.

Other workloads, host instructions including start-up, `BIFROST_NO_REG_PASS=1` against the default: `bench_fib` -1.5%, `bench_sort` +0.1%, `bench_mips`
+0.05%, `bench_memcpy` +0.1%, `bench_matrix` +0.4%, and +0.9% to +1.7% for the 130 to 170 million instruction runs (`json_test`, `jpegdec_t`, `bst_test`,
`hashtable_test`, `heap_stress`, `inflate_static`). Those are mostly translation: `jpegdec_t` compiles 247 blocks in 2.75 ms without register passing and
3.1 to 3.3 ms with it (about 1.5 us more per block). Pass-through adds about 0.1% more on each.

Checked with the compare-and-trap build (a layout entry against `cpu.regs[]` before every slot): the 57 JIT tests, `jit_reg_pass` (two new shapes: a register
handed over three blocks that do not touch it, and a block whose predecessors hold different parts of its entry registers) and 143 toybox, real-world and
integration tests, with and without `BIFROST_REG_PASS_THROUGH=1`. Not checked: a game, where pass-through might behave differently from the
benchmarks above.

## Register passing between chained blocks (2026-11-24)

The piece the Carry formation write-up below left open: a successor that receives the registers its predecessor holds in host registers skips the
loads of them (design and rules in `Docs/Development/JIT.md`, "Register passing"). Behind `BIFROST_CARRY=1`; `BIFROST_NO_REG_PASS=1` turns it off.

CoreMark, 20,000 iterations, one pinned core, five alternating pairs of the same binary with `BIFROST_CARRY=1` and with `BIFROST_CARRY=1
BIFROST_NO_REG_PASS=1`: host instructions 17.777 G to 17.585 G (-1.08%, the same to five digits in every run); cycles 4.716 G to 4.486 G
best of five (-4.9%), median 4.733 G to 4.528 G (-4.3%); iterations per second best of five 18,975 to 19,960 (+5.2%). CRCs unchanged. The cycles fall
by more than the instructions because the removed loads sat after stores to the same slot (store forwarding on the dependency chain), and the kept
values are register moves or nothing. Against Carry off, best of three alternating runs: 18.138 G to 17.585 G instructions (-3.05%), cycles 4.962 G to
4.475 G (-9.8%), 17,544 to 19,157 iterations per second (+9.2%). With `-v` on 2,000 iterations 262 chain edges enter a register entry and 163 enter
the plain entry of a block that has one. One benchmark; no game was run.

How it got there, in the order the numbers moved:

- First version, one canonical host register per guest register, a successor loading its first four reads, patching only on an exact match: 35 of
  932 edges entered the register entry (-0.3% instructions). A histogram of the edges said why: across 887 edges the successors read 1,784 registers
  first, the predecessor touched 742 of them (42%) and still held 312 (17%) at its exit. That 42% is the ceiling of this scheme, since it passes a
  register only when the predecessor read or wrote it; a register neither block touches would have to be kept alive across both.
- Copies in any `RP_HOSTS` register, an entry layout taken from the already translated predecessors (and result registers from the successors):
  94 edges, -0.55%.
- Entry set limited to registers the predecessors hold, so a register no predecessor holds loads lazily as before instead of making every
  edge from them miss: 62% of edges, -1.08%. Before that, CoreMark hung at 100 iterations. Bisecting by the number of register-passing compiles
  (the 254th block) and reading its code showed a taken edge that claimed `x0` in R12 although the block had just overwritten `x0`: the layout of the
  last deferred mid-block exit, emitted after the block, overwrote the member the block's own taken slot was read from at publication
  (`flush_deferred_side_exits` now restores it). A temporary build that compares every layout entry with `cpu.regs[]` before each slot
  (`cmp reg, [rbx+disp]; je; ud2`, not kept) is what makes this class of bug visible without a hang; it ran clean afterwards.
- Tried and dropped: six entry registers and a wider scan (CSEL family and CCMP admitted): 17.585 G instructions, the same as four.

Checked: `Scripts/Testing/verify_jit.sh` (112 differential fixtures, 14 threaded oracle runs, `jit_reg_pass` among them) passes with and without `BIFROST_CARRY=1` (differential replay itself runs without the feature); `jit_reg_pass` (new) and the 57 JIT tests of `run_tests.sh --filter 'jit|reg_pass' --strict --quick` pass with `BIFROST_CARRY=1`, and with the
compare-and-trap build; with that build the toybox, real-world and integration tests pass (143) apart from the four SDL/GL tests that also fail on a
headless baseline build, and the ART bootstrap (`test_android_jni.py`) creates its VM. Not checked: a game, the persistent cache with the feature on
(blocks with a register entry are not recorded), other hosts. Per block: `BlockEntry` keeps its size (144 bytes); a `RegPass` side-table entry is 32 bytes
for each block that has a register entry or a layout. Not done here (see [the follow-up](#register-passing-partial-entries-and-pass-through-2026-11-24)):
partial coverage and passing a register across a block that does not touch it. Still not done: loops (their pins preload at entry).

## Carry formation behind BIFROST_CARRY, and what did not help (2026-11-24)

With every conditional kind a mid-block exit, `translate_block` can go on past a forward conditional branch (design in `Docs/Development/JIT.md`, "Carry
formation"). CoreMark, 40,000 iterations, one pinned core, five alternating runs of the same binary with and without `BIFROST_CARRY=1`, loops with exits
already on: host instructions 36.555 G to 35.828 G (-2.0%); cycles best-of-five 9.841 G to 9.402 G (-4.5%); iterations per second best-of-five 18,265
to 19,130 (+4.7%). The validated 200,000-iteration run keeps all CRCs. With `-v` it forms 320 blocks with exits on CoreMark (28 without).

SpongeBob, 100 s from launch through loading into the lobby, one run each with `BIFROST_PROF=1 BIFROST_STATS_PERIOD=40`: no crash either way; total
process CPU 103.3 s with Carry and 115.3 s without; JIT samples 66.1% against 70.5%; 294,000 of 1.23 million blocks formed with exits; code cache
339 MB against 345 MB; guest instructions per block 8.7 against 5.3. One pair, loading work differs between runs, and the cold share of JIT samples
rose from 0.3% to 2.9%, which is the exit tails running: the fall-through is often not the hot side. Not repeated; the maintainer judged more
pairs not worth it.

Changes while tuning it: an exit tail now stores only registers that are dirty or pinned (a clean mapped register already matches `cpu.regs[]`; a loop
pin is clean in the allocator and ahead of memory); the formation is off while the persistent cache records (a Carry block is unrecordable and
`jit_disk_cache` failed with Carry on until then). A constant stored by the next `STORE_REG` is a `mov qword [slot], imm32` (`fold_ahead_kind_` 4):
-0.93% host instructions without Carry (36.555 G to 36.215 G) and -0.95% with it (35.829 G to 35.489 G), deterministic.

Tried and dropped: deferring the register writes of a non-loop block with exits (`keep_store_dest_`) changed nothing at first, because the deferral only
targets registers other than RAX, RCX, RDX and R8 and most values land there; allowing those registers made it worse (35.907 G against 35.829 G
instructions, best cycles 9.50 G against 9.36 G), since each clobber then spills the deferred value. Reverted.

Also tried and reverted: pinning guest registers in R12-R15 for a Carry block that is not a loop (the existing loop-pin selection with any register touched
at least N times, writes deferred, exits storing the dirty pins, every pin preloaded at entry). Carry on CoreMark, host instructions: 35.489 G without
these pins, 35.532 G with N = 4, 36.021 G with N = 3, 36.859 G with N = 2. The preload at every entry and the stores at exits cost more than the
eager stores they replace; the optimizer's forwarding has already removed most reads, so a register shows only two or three touches in a block.

What the remaining guest-register traffic could still give, from the CoreMark block trace (Lean blocks, same method as the ceiling above): 53% of the
register moves are loads at block entry, and a successor that received the registers its predecessor holds in host registers would skip 56% of those
loads, 30% of all moves, which is at most about 9% of host instructions before Carry merges some of those edges. It needs a second entry per block that
expects a register layout, a predecessor compiled knowing the successor's layout, and a patch-time check that the layouts still agree (the
predecessor still stores what it wrote, so the successor's registers are clean mirrors and recovery stays as it is). Built the same day: [register passing](#register-passing-between-chained-blocks-2026-11-24).

The generated code of a Carry block still shows, on CoreMark's state machine (`core_state_transition`): a store of each guest register at every
definition (the dead-store pass clears at each branch and memory op), the flag pack at both exits, one `lea` per guarded access with an offset, and a
`jmp` hop on the fall-through exit of the block's own final branch.

## Loops with CBZ/CBNZ exits become one block (2026-11-24)

First piece of the Carry plan that changes code: the primitive every merge needs, a conditional exit out of the middle of a block (design in
`Docs/Development/JIT.md`, "Loops with CBZ/CBNZ exits"). CoreMark's list loop (`0x400f58`: `ldr x2,[x2]; cbz x2,exit; ldr x3,[x2,#8]; ldrsh w5,[x3,#2];
cmp w5,w28; b.ne 400f58`) used to be two blocks, so its pointer and key were stored and reloaded each iteration; it is now one block with `x2` and
`x28` in R12 and R13. A first version skipped `optimize_ir` for such blocks (it assumes a branch ends the block) and came out 1.8% worse in
instructions, because every `STORE_REG` was followed by a reload of the same register; the optimizer's dead-store pass already clears its pending
stores at a branch and its forwarding keeps its cache across one, so it now runs. Another slip along the way: `compile_ir_branch` did not route the
marked op to the new compile function at first, so the block ended at the first exit with the normal fall-through chain, which was still correct
and is why CoreMark validated; the dump of the generated code (a block that stopped after the first test) is what showed it.

CoreMark, 40,000 iterations, one pinned core, five alternating runs with `BIFROST_NO_SIDE_EXIT=1` and without: host instructions 37.368 G to
36.695 G (-1.8%); cycles best-of-five 10.679 G to 10.379 G (-2.8%), but the machine was busy and the cycle counts swing by 10% between runs, so
only the instruction count is trusted. The full 200,000-iteration run validates all CRCs. Not measured in a game. The two stores of `x3` and `x5`
per iteration remain: they are live-out as far as the block knows.

Checked: `jit_side_exit` (the fixture and its script, six loop shapes against C, a fault inside a loop, five threads, in the default mode, with
exits off, `BIFROST_NO_CHAIN=1`, `BIFROST_NO_CHAIN_SKIP=1` and `BIFROST_IR_VALIDATE=1`), `make verify` and the strict quick suite (results in the
commit). Only CBZ/CBNZ exits were handled in this first step; `tbz`, `tbnz` and `b.cond` exits followed the same day (below). A loop with an inner branch that stays inside it, a `b.cond` after an `FP_CMP`, and exits through calls are not handled.

`b.cond` and `tbz`/`tbnz` exits (same day): `compile_bit_side_exit` is the `bt` of `BRCOND_BIT` with the block going on; `compile_cond_side_exit` repeats
`BRCOND`'s choice (a single-flag test of `cpu.nzcv_host`, or host flags loaded from pstate, with `resolve_arm_cond_with_carry`'s CF inversion undone
right after the `jcc`) and records `flags_in_host_`, `flags_from_sub_`, `flags_match_pstate_` and the inversion at the branch, so the tail can commit NZCV
(`materialize_flags_to_pstate`, which clobbers RAX, after the register stores) and unmap RAX before the chain slot. The fixture gained one loop for each of
the 14 ARM conditions, each run on ten edge values (zero, one, `INT64_MIN`, `INT64_MAX`, all ones) against a C model of the flags of `cmp`, and `tbz`/`tbnz`
loops on bits 0 and 63; 55 blocks form with exits on, 0 with `BIFROST_NO_SIDE_EXIT=1`. `make verify` passes (112 fixtures, 13 threaded runs). The strict
quick suite passed 413 of 415 on the final run: `test_fork_lock_contention` (the known flake) and `xwayland_wire`, which opens a window on the real X
display. `xwayland_wire` failed the same way on every build tried afterwards, including the 09:35 binary that had passed it in the earlier suite run
(guest SIGSEGV with a core dump on older builds, a hang on this one), so the cause is the desktop session, not the JIT; it was not traced further.

## Window register loaded once per chain (2026-11-24)

Found by reading the generated code of CoreMark's list loop (`BIFROST_JIT_DUMP=1`, bytes through `objdump -D -b binary -mi386:x86-64`): every block
that touches memory began its chained entry with `movabs r10, <window>`, a 10-byte instruction, because a chain into a memory block from a block
that never loaded R10 could carry a stale value. The cold prologue now always loads R10 (before the chain entry) and the per-block load is gone, so
the rule is that R10 stays the window base along a whole chain; the call sites already pushed and popped it around helpers.

Verification used a temporary build that compares R10 with the window base at every chain entry and traps (`ud2`) on a mismatch, run over the strict
quick suite: it caught `emit_native_libc_entry`, which called `jit_native_libc` without saving R10 (the old per-block load had hidden it). With
that fixed, `native_libc`, `native_libc_mt`, `jit_native_libc` and `jit_native_libc_glibc` pass under the checking build. The check was removed from
the source afterwards. Two other failures under that build were artifacts of the copied binary: `fork_stuck_report` counts host stack lines named
`bifrost-emu(`, and `jit_disk_cache` also differs under the checking build; both pass on the installed build and on the final binary.
The full strict quick suite on the final binary passed everything except `test_fork_lock_contention` (the fork quiesce flake recorded in the
Tier-2 removal entry, which fails on the older build too).

CoreMark, 40,000 iterations, pinned to one core, five alternating runs of the installed build and this one: host instructions 38.44 G to 37.37 G
(-2.8%), cycles best-of-five 10.59 G to 10.34 G (-2.4%), iterations per second best-of-five 16,828 to 17,219 (+2.3%). One benchmark; no game was
timed. The rest of the code on that path, read the same way and not changed: the flag pack (`lahf; seto; mov`, needed for a precise fault in
the successor), the effective-address `lea` before each guarded access with an offset, and the `jmp` the fall-through exit of a conditional
branch takes to the shared epilogue.

## SpongeBob host profile with perf: dispatch and translation after loading (2026-11-24)

`perf record -F 997 -p <app pid>` for 45 s starting 33 s after launch (the game was loading into the lobby by itself; nobody interacted; the repo build,
`asgard --emu`), 56,345 samples, one run. By library: generated code 82.4%, the emulator binary 7.0%, the GPU driver (`libgallium`) 5.5%, kernel and
unresolved 2.5%, libc 1.4%, libm 0.7%. The named emulator symbols are small: `FrostJIT::run_block` 1.16%, `native_structure` 0.33%, `translate_block`
0.32%, `optimize_ir` 0.17%, `bind_ibl` 0.11%, `try_chain_block` 0.09%; the dispatcher and translator together come to about 3% of the samples. The
12.2% dispatch and 7.0% translate in the `BIFROST_PROF` exit report of the same game cover the whole run, so they belong to the first half minute of
loading (about a million blocks translated), which the persistent JIT cache is for, not to steady state. No cheap win is left in dispatch or
translation once the game is past loading; the time is in generated code, where entry plus exit are about 22% of the JIT samples and guest state moves
39.5% of the body (previous section).

## Carry loop report on a game, and chain-edge carrying (2026-11-24)

`BIFROST_PROF=1 BIFROST_PC_HIST=1 asgard --emu <repo build> start com.tiltingpoint.spongebob`, 100 s through loading into the lobby, which the game reaches by itself (the maintainer
skipped some dialogue; no level was played, so not gameplay), one run: JIT 68.8% of samples, dispatch 12.2%, translate 7.0%; body state moves 39.5% of the body (entry 11.0%,
exit 11.0% of JIT samples). The loop report: **the 200 hottest blocks cover only 27.4% of the JIT samples**; of that, loops of several blocks hold
1.4%, single-block loops 4.6% and everything else in the top 200 (calls, returns, straight-line code) 21.5%. The other 72.6% is in blocks outside the
top 200. The three multi-block loops found hold 0.5%, 0.4% and 0.4%. So at start-up the time is spread thinly over a very large number of blocks,
and a Carry that promotes hot loop regions would reach about 1% of it. A cooking level may look different (Unity update loops, the renderer); it was not
measured.

What the flat profile does suggest is carrying registers across chain edges everywhere, not only in loops. A simulation on the CoreMark trace used for
the ceiling above (same method and limits): merge a block into its predecessor when it has exactly one observed predecessor, so the pair is one
unit that loads each live-in once and stores each written register once. Moves removed: 15% with at most 2 blocks per unit, 26% with 4, 30% with 8,
31% with 16 (986 of 1,156 blocks have a single observed predecessor; units average 2.2 blocks). That needs no profile, so it works on a flat
profile, but it is far below the 63-84% an oracle gets by pinning the busiest registers of a loop, and it ignores the stores that side exits still
need. Both numbers are CoreMark-only upper bounds.

Two checks on that simulation, same trace. It built each unit from the path that actually ran, which is perfect branch prediction. With a fixed plan
instead (follow each block's most frequent successor, only when that successor has no other predecessor; the plan is right 92% of the time and covers
775 of 1,155 blocks) the numbers hold: -15% (2 blocks), -25% (4), -28% (8). But the plan needs to know the likely successor, and a game's branches may
be less biased than CoreMark's. And 87% of CoreMark's block entries end in a conditional branch, 5% in an unconditional `b`, 3% in `ret`, 3% in `bl`:
following only unconditional jumps reaches about 5% of the edges, so a merge has to continue past conditional branches, and those need a side exit.
Lean's `BlockEntry` has exactly two chain slots (`chain_patch_off`, `taken_chain_patch_off`) and the chaining, unpatching, MT cell, persistent-cache,
replay and invalidation code all assume at most two static exits per block, so a block with a mid-block side exit means generalizing all of them first.

What a merge that needs no profile would reach: continue a block past a forward conditional branch along its fall-through (contiguous code, so
`code_words_` stays simple; the taken side becomes a deferred exit). On the same trace the block entries split as: forward branch falling through
33.1%, backward branch taken 29.3% (loop edges), forward branch taken 13.8%, backward branch falling through 11.2%, unconditional `b` 5.0%, `ret` 3.0%,
`bl` 2.9%. The policy merges 23% of entries with 2-block units and removes 6.9% of the register moves (9.8% with 4 blocks, 11.2% with 8), about 2-3% of
host instructions at 3.5 per guest instruction. The profile-guided plan above reaches 25-28% because it also follows loop and taken edges. So the
side-exit machinery (a new mid-block branch form, deferred exit tails with state capture, stub bookkeeping for the chain slots, and replay disabled for
such blocks) would buy a few percent on CoreMark; it was not built.


## Carry loop report: first numbers (2026-11-24)

The report (`Carry/LoopReport.cpp`, printed with `BIFROST_PROF=1 BIFROST_PC_HIST=1`) on CoreMark at 100,000 iterations (one run,
`Tests/Unit/coremark.elf`): 112 hot blocks cover all the JIT samples; 41.0% of them sit in cycles of several blocks, 16.9% in single-block loops (Lean
already pins their registers) and 42.2% elsewhere (calls, returns and straight-line code, which have no static cycle). The ten hottest multi-block loops
are 2 to 5 blocks and 6 to 34 guest instructions; four of them touch 2 to 4 registers, the biggest touch 9 to 13, so a cap of
eight carried registers does not hold the largest loops whole. The loop of five blocks (head 0x401f84, 9.9% of the samples) moves 36 registers per pass
now and uses 13 distinct ones.

What this does not say: the "elsewhere" 42% includes loops that run through a call or a return, which the static successors miss; one benchmark, not a
game; blocks are counted once per pass, not weighted by which arm of a branch runs; the register counts come from the IR after optimization (loads
and stores of guest registers, not host moves). A game run with the same switches is the next measurement (the maintainer plays it; nothing here
launches one).

## SpongeBob profile with the stats counters off (2026-11-24)

`BIFROST_PROF=1 asgard start com.tiltingpoint.spongebob`, the installed build, stopped with `asgard stop` after about 83 s (exit 143); the
maintainer played it, and I did not check which screen it ended on (the log shows loading and ad-SDK start-up, with futex stalls of up to
16 s on `HeapTaskDaemon`, so treat it as start-up, not steady gameplay). One run; the sampler counts CPU time at 100 Hz and lost 69 samples.

| Where | Share |
|---|---|
| Samples | JIT 69.4%, dispatch 12.2%, translate 7.2%, interpreter 2.3%, other 8.9% |
| JIT samples | entry 10.6%, body 75.7%, exit 11.5%, cold 0.2%, shared stubs 2.1% |
| Body by operation | guest state moves 40.9%, memory with guards 21.9%, integer ALU 14.4%, branches 14.1%, FP and SIMD 6.0%, flags 2.7% |
| Code with spills or reloads | 11.7% of body |

Against the first run the same day, which also set `BIFROST_STATS_PERIOD=30`: entry was 24.6% there and 10.6% here. That switch adds two
read-modify-write instructions to every block entry, so the earlier entry and exit figures were inflated and are not used.

In shares of all samples: body state moves 0.694 x 0.757 x 0.409 = 21.5%; entry plus exit 0.694 x 0.221 = 15.3%; memory with guards
(the access itself included, not only the bounds compare) 11.5%. If all of entry and exit is register traffic, which was not separated,
guest register moves are about 37% of the samples. The carry ceiling above (63-84% of moves on CoreMark) would then bound a gain near
23-31% of CPU time, optimistic for the reasons listed there; this run does not say how much is reachable.

## Carry ceiling: guest register moves in CoreMark (2026-11-24)

Question: how much of the register traffic at block edges could a second JIT that keeps registers across blocks remove? Method, a simulation
and not emitted code: `BIFROST_BLOCK_TRACE=0-0xffffffffffffffff` on `Tests/Unit/coremark.elf` (30 iterations; arguments `0x0 0x0 0x66 30`)
logs every cold and chained block entry (self-loop iterations are not logged, and those loops are already pinned). Each logged pc was
turned into a block from `aarch64-linux-gnu-objdump -d` (it ends at the first branch, call, return or `svc`, at most 32 instructions), with
guest registers read and written taken from a mnemonic table. Cost per block entry: one load for each register read before it is written, one
store for each register written (what Lean does at exit). Carry was modelled by choosing, for each window of consecutive block entries, the
K busiest registers (with foresight) and charging them one load and one store per window. The throwaway script is not in the repository.

Result: 1,451,564 block entries, 6,133,370 guest instructions, 1,156 distinct blocks; 5,679,769 moves, 0.93 per guest instruction and 3.91 per
block entry. Moves removed:

| Window (blocks) | K=4 | K=6 | K=8 |
|---|---|---|---|
| 32 | 63% | 71% | 76% |
| 128 | 66% | 77% | 83% |
| 512 | 66% | 77% | 84% |
| 2048 | 64% | 75% | 82% |

The busiest registers by share of all moves: x2 27%, x3 13%, x0 10%, x4 8%, x5 6%, x1 5%. If a move is one host instruction and CoreMark runs
about 3.5 host instructions per guest instruction (an earlier profile in this file, an older build, not re-measured), moves are about a quarter of host instructions
and the table is worth up to about 17-20% of them.

Limits: one workload with a small hot set (1,156 blocks), where a game has far more; foresight in choosing the registers; the register
sets come from a mnemonic table (atomics and SIMD-to-GPR moves are rough); Lean's forwarding inside a block is not modelled beyond "one load
per live-in"; flags, PC stores and FP/vector state are not counted; calls, helpers, fault stubs and the spills caused by reserving K host
registers are not charged beyond two moves per pinned register per window; nothing was checked against emitted host code. Read it as an upper
bound for CoreMark, probably optimistic for games.

## Tier-2 regions removed (2026-11-24)

The maintainer decided to remove Tier-2: it was written before the JIT had MT chaining, it was not designed for MT, and it was not cheap
to profile. The guide's Tier-2 sections (loop discovery, trials, phase feedback, region publication, calls and returns) are in git
history before this change; the dated write-ups below ("Tier-2 exits that chain", "Tier-2 through calls and returns", "Tier-2 without
a Tier-1 tax") stay as the record of what it did.

What the numbers said at the end (all from earlier sections, not re-measured): CoreMark +4.7% at 200,000 iterations and +2.1% at 40,000
over Tier-1 (2026-11-24 roadmap), a particle loop 7.7% fewer cycles, no game run with it on, and its instrumentation had cost CoreMark
18-29% before a decided block was retranslated clean (about 3.4% after). In MT mode every candidate head carried a `lock xadd` counter.
A 60 s SpongeBob loading run on 2026-11-24 had Tier-2 off (`tier2: hot_heads=0 regions=0`), so it is not in that profile.

Removed: `Source/FrostJIT/Tier2/` (trace collector, planner, region compiler, promotion, trials, feedback, profiling), the hot-head counter
at block entry, branch-profile counters, the work probe, `BlockEntry`'s Tier-2 fields and `is_region`, the CPU's trial and feedback
slots, the stale-pc ring (`invalidate_dispatch_pcs`) that only Tier-2 redirects used, the `private_entry` and `force_fwd` parameters, the
timed-sampling branch of the MT self-loop back edge, and the switches `BIFROST_TIER2`, `_HITS`, `_TRACE`, `_TRACE_VERBOSE`, `_GRAPH`,
`BIFROST_T2_REGIONDUMP`, `BIFROST_JIT_SUPERBLOCK_LIMIT` and `BIFROST_NO_CALLREGION/DESTSRC/RDCE/LICM/KEEPRES/EXITCHAIN`. The `tier2:`,
`tier2 lifetime`, `block-runs` and `Tier-2 measured payoff` stats lines and the `regions=` count of `MT publication` are gone. Tests
removed: `jit_tier2_discovery`, `_feedback`, `_measure`, `_rate`, `_mutex`, `tier2_smov`, `tier2_calls`; the Android bionic and package
tests lost their `tier2` mode. `jit_mt_tier2` became `jit_mt_loops` (no Tier-2 modes); `jit_mt_publication` lost its promotion and
targeted-invalidation checks.

Coverage that went with it: loop-carried SMOV through a region (`tier2_smov`), region calls and returns, and the region result oracles.
Tier-1 self-loop pinning keeps `jit_selfloop_pins` and `jit_pin_inplace`. The multi-block SSA graph in `IR/SSA/` has no user now; it stays
under `make test-ir-ssa`. Some inline-guard paths (`defer_guards_` false) were Tier-2's and may now be unreachable; they were not removed.

Checked: full build with no warnings (root binary 5.88 to 5.73 MB), `make verify` (112 differential fixtures, 12 threaded oracle runs),
`test_jit_mt.sh` (default, no-chain, no-chain-skip), `test_jit_mt_publication.sh` and the suite's JIT, fork, memory and SIMD tests (all passed
except `test_fork_lock_contention`). That test also fails on the installed pre-removal build: 6 of 7 runs on the new build and 5 of 6 on the old
one, each with `fork N: child did not exit within 8 s`, most after `[fork] could not quiesce all locks within 3 s; forking without them`
(`Threads.cpp`). The fork loop try-locks every lock and gives up after 3 s against seven hammering threads, and the child then inherits locked
state; it is independent of Tier-2 (no trial locks exist with Tier-2 off) and not fixed here. Not run: games, the window tests, the interpreter
(`--no-jit`) category of the suite.

## Hotspots from IBS and the allocation profile: tag untag and scalar FMAX/FMIN zeros (2026-11-24)

Method: one run of the headless ART bootstrap (the translation yardstick's root, `BIFROST_NO_ASLR=1`, pinned to one core) under
`perf record -e 'ibs_op/cnt_ctl=1,swfilt=1/u' -c 50021` with `BIFROST_REGALLOC_PROFILE` set. The profile's rows give the host byte range of
every emitted IR op (`host_begin`, `host_end`, `ir_op`), so each sampled ip attributes to an IR op kind without disassembly, and
`BIFROST_JIT_DUMP=1` plus `objdump` in the same run gives the instruction under each ip. IBS counts dispatched ops, so the counts are
valid on a loaded machine (a game was running). Only 17% of the samples were in generated code (the rest is translation); the
generated-code samples were 43% `LOAD_MEM`/`STORE_MEM`, and `shl r,8` plus `shr r,8` were 13.6% of all of them.

**Tag untag in one instruction.** Android data accesses untag their address (`Memory::data_address`) with `shl 8; shr 8`, after a `lea`
or copy: six host instructions per access. The Tier-1 scalar and 16-byte guards now clear the tag with `and reg, [window_base - 16]`
against a mask word in the header page (`Memory::JIT_UNTAG_MASK_OFF`, next to the software-check flag, so it is a 4-byte instruction;
the two bound tables moved down by 8), and an access with no offset copies with `mov` instead of `lea`. Elsewhere (helpers whose limit is
an immediate, where `WIN_REG` may not be loaded) the shift pair stays. Same workload, same sampling, base against new: generated-code
samples 37,683 to 35,741 (-5.2%); `LOAD_MEM` 10,022 to 8,442 (-15.8%), `STORE_MEM` 4,119 to 3,538 (-14.1%), bytes per row 30.2 to 26.2 and
29.5 to 25.5; `STORE_REG` and `LOAD_REG` moved by 1.5% (noise). Cycles were not compared.

**Scalar FMAX/FMIN with a zero result stay native.** The vector forms had been fixed for this on 2026-10-16 (see below); the scalar
emitter still sent every zero result to the interpreter step (`xorps; ucomis; je`), so `fmax(x, 0)` stepped the interpreter for every
negative `x`. It now runs the operation in both operand orders and ANDs (max) or ORs (min) the results: six instructions in either
version, no zero case, NaN inputs still take the cold step. A throwaway loop (`fmax s, x, 0` then `fmin s, y, 5`, half the inputs
negative, 5.12 million iterations, base against new): 864 to 44 host instructions and 254 to 11.2 cycles per iteration; the result equals
QEMU's. Not measured in a game; the 2026-10-16 SpongeBob profile that found the vector case listed scalar FMAX/FMIN as the same
pattern.

Checked: `jit_fp_scalar_fminmax` (new: every pair of 12 special values, S and D, all four operations, upper bits of the result; passes
on the interpreter, QEMU and the old JIT before the change; a mutant that ORs for max fails it), `android_loader_host`'s tagged-access
check (tags 0, 2, 0xb4 and 0xff against the interpreter, with no interpreter steps; a mutant that clears bit 20 of the mask word fails it),
`verify_jit.sh` (114 differential fixtures, 12 threaded oracle runs) and the unit, Toybox and real-world sets except the window-opening
stats test: 286 of 287 pass. The failure, `test_fork_lock_contention`, is load-sensitive and fails on the old build too (alone, base 5 of 5
passes and new 7 of 8 pass, the one failure while the machine was compiling). Not tested: a game with these changes, Tier-2 with tagged
pointers beyond that check, a disk cache written by an older build (the cache key includes the build id, so none is reused).

**A live game, before these two changes.** SpongeBob (installed build) under IBS for 60 s on all its threads (`perf record -p`, with
`ptrace_scope` 0 so the code bytes under each sampled ip could be read from `/proc/PID/mem` and classified by instruction shape):
84.1% of the samples were generated code, 7.6% the Mesa driver and 6.4% the emulator's C++. Of the generated-code ops: `shl`+`shr` (the
untag above) 11.9%, guest state loads 11.7% and stores 11.0%, bound compares `cmp r,[r10-N]` 9.8%, `lea` 7.0%, FP and SIMD 7.2%, flag pack
2.8%. The hottest loops are byte-wise pixel and copy loops, and each iteration of an MT self-loop pays its back edge: the preemption poll
(`movabs rax,&epoch; mov eax,[rax]; cmp eax,[rbx+seen]; jne`) is about 6.3% of all generated-code ops and the callback-sentinel check
(`movabs rax,<pc>; cmp rax,[rbx+jit_stop_pc]; je`, three ops because an Android pc does not fit the imm32 form) about 4.7%. A chain exit
(`movabs r11,<cell>; jmp [r11]`) is 4.4% on the jump alone. `BIFROST_PROF` on the same game: entry 11.8%, body 75.4%, exit 11.9% of JIT
time; body by operation: state moves 37.8%, memory with guards 26.1%, branches 13.1%, integer ALU 11.1%, FP and SIMD 9.9%. Candidates not
done: an epoch word reachable from a live register instead of a 64-bit constant; chain cells inside the code buffer's reach
(`jmp [rip+disp32]`).

**Tier-2 and the dispatcher (same day).** A controlled run of SpongeBob (same launch, same switches, 60 s from 40 s after launch)
sampled 12.7% more with Tier-2 than without, while the generated code itself was only 1.5% more: the rest was the C++ dispatcher
(`run_block` 0.70% to 2.81% of all samples, `bind_ibl` 0.15% to 1.71%, plus `flush_stat_tls` and `tier2_measure`). A throwaway census of
dispatches (per thread, target pc, and which cache resolved it) showed 35 threads dispatching heavily instead of 5, the slow shared-table
lookup resolving 39% of dispatches instead of 6.7%, and half of all dispatches landing right after a call. The cause is in the code: every
decided trial ran `invalidate_dispatch_cache()` twice (the head redirect, then the settle's retirement), and that bumps one global
generation, so each of the game's threads emptied its last-block cache and inline cache and refilled its whole IBL table at its next
dispatch (an Android game has about 300 threads and 483 decided trials in 4.5 minutes). The old entries stay valid: a finished trial's
wrapper forwards to the decision, and a settled block is replaced by a clean translation of the same code. MT Tier-2 head redirects, settles
and region retirements now queue just the affected pcs in a ring (`invalidate_dispatch_pcs`, 1024 slots) that each thread applies at its next
dispatch, and a thread more than a ring behind wipes its own caches; real invalidations (guest code or mappings changed) keep the full wipe,
and so does ST. `jit_mt_publication` checks that a targeted invalidation leaves the generation alone, drops exactly the named pcs from another
thread's inline cache and IBL, and that a lapped thread wipes; a mutant that skips the drop fails it. The existing Tier-2, MT and chain unit
tests (27) and `verify_jit.sh` pass. Not measured: the game with the change (the run was cut short when its window closed), so it is not yet
known how much of the +12.7% this removes. Trials still run the head through a C++ wrapper (`tier2_measure`) with the IBL unbound while they
last, which this does not touch.

**Back-edge sentinel compare, same day.** The self-loop back edge of published MT code compares the next pc with
`cpu.jit_stop_pc` on every iteration. For a pc that fits imm32 that is one `cmp qword [rbx+off], imm32`; an Android pc does not, so it
loaded the pc with a 10-byte `movabs` first. It now compares the sentinel's low 32 bits with `cmp dword [rbx+off], imm32`: an equal
sentinel always matches, and a different one sharing those bits only leaves early, where the dispatcher compares the whole pc. A wide
self-loop (head at 0x7360000000, `add; add; subs; b.ne`, 5000 iterations per run): 15.1 to 14.1 host instructions per iteration; cycles
did not move measurably (the loop is bound by the poll's load chain). The compare then moved off the iteration altogether: the sentinel cannot change while the loop runs, so it is checked once per entry
(`emit_selfloop_stop_entry_check`, before the body start the back edge jumps to). If it names the head, the entry sets
`cpu.jit_epoch_seen` to the epoch plus 2^30, which the first back edge's poll cannot match, so the loop still runs one iteration and
leaves through the same exit. The same wide loop: 15.2 host instructions per iteration with the `movabs` compare, 14.1 with the low-32
compare, 12.2 hoisted (-20% against the first). Cycles were not a usable measure: the same code ran from 69 M to 110 M cycles
across 20 alignments of the loop body (a throwaway pad switch, not committed), and most alignments gave 88-92 M against 87 M for the
old code at its one alignment. A mutant that adds 0 instead of 2^30 fails `jit_mt_publication` (mode 2 loops all 5000 iterations).
`verify_jit.sh` and 74 JIT, MT and Tier-2 unit tests pass. Not measured in a game.
Dropping the compare was considered and rejected: tests set the
sentinel to a loop's own head (`jit_mt_publication` mode 2 needs exactly one iteration) and this history says a host runner returning to
real guest code must be able to set it to a real address, so the compare is part of the contract. `jit_mt_publication` now runs its
self-loop checks at a low and at a wide head; a mutant that compares `target_pc + 1` fails the wide one. `verify_jit.sh` (114 fixtures, 12
threaded oracle runs) and 122 of 123 JIT, MT and Tier-2 unit tests pass; the one failure is the load-sensitive `test_fork_lock_contention`.
Not measured in a game.

## FP equality compare and branch on the raw ucomis flags (2026-11-23)

The scalar `fcmp` + `BRCOND` fusion (the section two down) left EQ and NE on the old sequence: `ucomis` sets ZF for an unordered compare as
well as an equal one, so EQ is ZF without PF and NE is the reverse, which one `jcc` cannot say. They now use the raw flags too, with a
`jp` ahead of the ZF jump: EQ is `jp over; je taken` (unordered falls through), NE is `jp taken; jne taken`. The operand order does not
matter for an equality, so there is no swapped form. The exits convert the raw flags exactly as for the other conditions. A self-loop
back edge retargets only the ZF jump past the patchable slot (`note_selfloop_jcc`); the `jp` of an NE keeps landing on the slot,
which is patched to the body, and replay finds the unpatched slot where it always did.

Measured on one throwaway kernel (two compares per iteration, `if (l2 != 0) inv = 1 / l2` and `if (w == 1) ...`, 20% zeros and 50%
ones in the data; both exits live, as the successor starts with an FP load): 587,437 to 566,962 host instructions per repetition
(-3.5%), checksum equal to QEMU and to the old build. The nine game kernels are unchanged within 0.05% (none compares floats for
equality), checksums equal. A dead exit should gain more; that case was not measured. Cycles were not compared.

Checked: `jit_fcmp_branch` already covered EQ and NE against every outcome (it passed before this change on the old sequence and passes
now, also under `BIFROST_JIT_VERIFY=1`); a mutant that drops the `jp` fails it. `verify_jit.sh` (113 differential fixtures, 12 threaded
oracle runs), 100 name-filtered unit tests and 65 Toybox and real-world programs pass. Not tested: gameplay, Tier-2 (it keeps the old
sequence), multi-threaded self-loops with an NE back edge beyond what `jit_fcmp_branch` and the threaded oracle runs contain.

## Translation cost: no Tier-1 SSA, no store footprints outside verify, flat vreg tables (2026-11-23)

Chosen by the maintainer over cross-block register allocation: make translation itself cheaper first. Workload: the headless ART
bootstrap (`Scripts/Android/test_android_jni.py`'s command in a fixed copy of its root), real ART creating its VM: 92.7 thousand blocks
translated in a 1.6 s run, of which the JIT's own `[JIT] compile:` line says about 1,050 ms were translation (11.3 us per block).
`perf record` call graphs are not permitted here (`perf_event_paranoid` 2), so the flat profile was grouped by function: the scalar SSA
stages (build, optimize, lower, validate) were 11.3% of all samples, `optimize_ir` 6.9%, `translate_block` 5.6%, codegen and register
allocation 11.6%, `malloc` and `free` 18.7%, hash-table inserts and rehashing 7.1%.

Three changes, all removing work:
- Tier-1 no longer runs the scalar SSA adapter (`optimize_ir_ssa`) on every block. It stays for Tier-2 planning and behind
  `BIFROST_TIER1_SSA=1`. Translation: 1,051 to 695 ms (-34%), 11.3 to 7.5 us per block.
- `record_verification_stores` cleared two 4096-entry tables (36 KB) for every translated block and built a footprint nothing reads
  except differential replay (`BIFROST_JIT_VERIFY`, `Dispatch.cpp`). It now runs only then. Translation: 705 to 618 ms (-12%). Found
  by a throwaway `LD_PRELOAD` shim that recorded the caller and size of every `memset` of 256 bytes or more (two sites ran once per
  block, 32.8 KB and 4.1 KB); a 4096-entry refill of `vreg_last_use_op_` per block was the third, worth about 1% (697 to 681 ms in one pair of
  runs, 697 to 695 in the other) and not kept.
- `optimize_ir` kept its per-block state in `unordered_map`s and an `unordered_set` of vregs (constants, copies, the register-forwarding
  cache, the live set, the dead-store table) and wrote a `last_def` map nothing read. They are now `EpochTable`s, thread-local arrays
  whose slots carry the epoch they were written in, so a block clears them in O(1) and allocates no node (calloc'ed, so untouched pages
  cost nothing). Translation: 634 to 491 ms (-22%). The optimizer's IR dump is byte-identical to the previous build's on 11 programs
  (about 190,000 lines: CoreMark, six game-style kernels, two busybox applets and three fixtures). Per-source reference counts to skip
  the scans in `clear_source` and the forwarding cache's invalidation measured no gain (473 to 477 ms against 475 to 488) and were
  not kept.

Together: translation 1,056 to about 500 ms (-52%, 11.4 to 5.4 us per block); the whole ART startup 1.572 s to 1.020 s elapsed (-35%),
6.40 to 4.00 G cycles (-37%), 10.80 to 6.96 G instructions (-36%), over eight runs each.

What SSA bought, which is what is given up: CoreMark at 200,000 iterations executes 190.03 G instructions with it and 191.24 G without
(+0.64%), same CRC; over 16 code placements at 20,000 iterations the mean cycles were 5.390 G with it and 5.500 G without (+2.0%, the
ranges overlap: 5.20-5.62 and 5.41-5.66 G); the ART code is 8.18 MB with it and 8.21 MB without (+0.4%); the nine game-style kernels
move by under 0.1% either way. Not measured: a game.

Checked (on the final build): `verify_jit.sh` (113 differential fixtures, 12 threaded oracle runs), 100 name-filtered unit tests, 65 Toybox
and real-world programs, and `make test-ir-ssa` (21,839 checks, which exercise the adapter directly) pass. `jit_mt_publication` timed out once in the
unit run: it builds the host library first, my header change made that a full rebuild inside its 120 s budget; alone it passes (twice).

Left in the profile after this (share of all samples, final build): `translate_block` 7.6%, `optimize_ir` 6.8% (spread across its passes; no
single loop stands out), `malloc`/`free` about 2.6%, `swap_guard_state` with `compile_guarded_mem` 2.7% (each deferred guard copies a ~460-byte
`GuardState`), `vec_cache_may_enable` and `fp_cache_may_enable` 1.8%, `remember_code_granules` with its map 1.9%, `decode` and `translate_to_ir`
2.2%. perf call graphs are not permitted here, so inclusive times per phase are not known.

## FP compare and branch on the raw ucomis flags (2026-11-23)

Next in the block that exposed the widening multiply: `fcmpe s31, s30; b.mi` was `ucomiss`, then `seta`, `setb`, `cmovp` and a `cmp`
between zeroing and constant moves (nine instructions) to build the flags a subtraction would leave, which one `jcc` then read. The flags
were built for any later consumer, and every exit stored them whenever its successor was not proved to overwrite them.

Now a scalar `fcmp` whose next op is a `BRCOND` (any condition but EQ and NE) leaves the raw `ucomis` flags and the branch is one jump.
Unordered sets CF, ZF and PF, so GE, LT, GT, LE, VS and VC read them directly (`jae`, `jb`, `ja`, `jbe`, `jp`, `jnp`) and HI, LS, MI,
PL, CS and CC do after swapping the compare's operands (`jb`, `jae`, `ja`, `jbe`, `jbe`, `ja`); EQ and NE need ZF without PF, two jumps,
so they keep the old sequence. An exit that must store NZCV converts the raw flags first (the old sequence, one `mov`/`cmovp` more in the
swapped order, then the pack), so a live exit costs about what it did and a dead one nothing. Mechanism:
[the guide](JIT-guide-2.0.0-beta.3.md#scalar-fp-in-the-xmm-caches).

The first version regressed `cull` by 2.4% and `particles` by 0.9%: their exits are all live, because the dead-NZCV scan stopped at any
scalar FP instruction other than `fcmp` and these blocks begin with `fmul`/`fmadd`, and the swapped conversion costs two more
instructions. The scan now skips scalar FP data processing (everything in that class except `fcsel` and `fccmp`, which read the flags;
`fccmp` only writes them, so excluding it is conservative, not needed).

Measured (host instructions per frame on the nine-kernel set, against the build after the multiply change; checksums equal):
`cull` 845,817 to 747,001 (-11.7%), `collide` 176,320 to 164,939 (-6.5%), `particles` 446,826 to 426,759 (-4.5%); the six others within
0.1%. The two changes together took `collide` from 204,949 to 164,939 (-19.5%). FP benchmark outputs match; cycles were not compared.

Checked: `jit_fcmp_branch` runs every ARM condition against every outcome (greater, equal, less, unordered, signed zeros, infinities,
subnormals; 16 values squared) in both precisions with live exits (`mrs` on both), dead exits, an `fcsel` after scalar FP arithmetic, an
`fccmp` after it, and loops whose back edge is the compare and branch; the expected outcome comes from an integer model of the bit
patterns (a C comparison would compile to the instruction under test). QEMU, the old build and the new one agree, also under
`BIFROST_JIT_VERIFY=1`. Mutants that fail it: HI on the wrong jump, the swapped conversion without its unordered fix, `fcsel` taken as
flag-neutral. `verify_jit.sh` (113 differential fixtures, 12 threaded oracle runs), 100 name-filtered unit tests and 65 Toybox and
real-world programs pass.

Not measured: gameplay, cycles, Tier-2 (it keeps the old sequence), EQ and NE branches (done later the same day, the top section), the vector compares (`fcmeq`, `fcmgt`), and
a successor that starts with an FP load or store (the scan still stops there, as a load can fault).

## Widening multiply-accumulate is extend, multiply and add (2026-11-23)

Found by reading the generated code of a hot block, not from a profile: the loop body of the `collide` game-style kernel
(`ldp w2, w1, [x0], #8; umull x2, w2, w6; umull x1, w1, w6; ...`, 9 guest instructions, 572 bytes of x86). Each `umull` was about
16 host instructions: the old emitter for `SMADDL`/`UMADDL`/`SMSUBL`/`UMSUBL` called `clobber_flags`, flushed and invalidated RAX, RCX
and RDX (stores to the frame), loaded both operands into RAX and RCX (reloading what it had just stored), extended them in place,
multiplied, then loaded the accumulator into RDX and added it, which for `umull` (Ra = XZR) is `mov edx, 0; add rax, rdx`.

Now the translator lowers the four instructions like `MADD`: `SEXT`/`ZEXT` 32 of both operands, a 64-bit `MUL`, then `ADD`/`SUB`
against Xa (XZR reads as a constant 0 and folds). The emitter, the four IR ops and `emit_aux` are gone; `aux` stays, as the SIMD
element and lane carrier. Mechanism: [the guide](JIT-guide-2.0.0-beta.3.md#widening-multiply-accumulate).

Measured (host instructions per frame, the difference of two repetition counts, one pinned core, nine kernels reconstructed in one
source; every checksum equal to the old build's): `collide` 204,949 to 176,287 (-14.0%), `skinning` 2,388,156 to 2,326,568 (-2.6%);
the seven others (only these two kernels contain a widening multiply) within 0.2%, in both directions. CoreMark executes 295.435
billion instructions on both builds (the runs differ by under 0.001%), `crcfinal` 0x4983. Cycles were not compared (a game was running on the machine).

Checked: `jit_maddl` now sweeps 4,000 random operand pairs through ten forms (high halves are junk the W views must ignore),
register aliasing, a three-instruction dependent chain and a loop-carried accumulator; QEMU, the old build, the new build with
`BIFROST_JIT_VERIFY=1` and `BIFROST_IR_VALIDATE=1`, and `--no-jit` agree. Mutants (signed read as unsigned and the reverse, `SUB`
emitted as `ADD`, the second operand left unextended) each fail it. The first version of the sweeps passed a sign-extension mutant:
GCC compiles a C widening multiply into the instruction under test, so it compared the JIT with itself; the references now use a
shift-and-add multiply (`ref_mul`). `verify_jit.sh` (112 differential fixtures, 12 threaded oracle runs), 99 name-filtered unit
tests and the 65 Toybox and real-world programs pass.

Trap: a build tree made by copying another one (`cp -a build/X build/Y`) keeps `.d` files that name the old directory, so a header
change does not rebuild the copy's objects and the binary mixes enum values; build such A/B trees from scratch (24 s here).

Not measured: gameplay, the Android runtime (ART's `smull` for `long` arithmetic), cycles, Tier-2 beyond the verify fixtures.
Left in the same block, for the next step: the scalar-FP `fcmp` + `b.mi` pair is 9 host instructions (`ucomiss`, two `set`s with
their zeroing moves, a `cmovp`, a `cmp`, then the branch); the `ldp` loads are followed by a `mov edx, edx` the loads already make
redundant; the generic scans of `aux` as a vreg (`BlockCompiler`, `RegionPlanner`, `RegionCompiler`, `RegisterAllocator`, `SSA`) have
no user left and filter by value range.

## Game profiles: Zenless Zone Zero and Umamusume (2026-11-23)

Read-only measurements, one unattended run of each (the title, loading or connect screen, not gameplay), HEAD `c5b66667`.
Method: `perf record -e ibs_op/cnt_ctl=1,swfilt=1/u -c 200003` on the whole launch with `BIFROST_PERF_MAP=1`; the launching script reads
the game process's JIT code buffer through `/proc/PID/mem` at about 60 s (`ptrace_scope=1` allows it for descendants) and, for edges, the
chain cells, then every sampled host instruction is classified by pattern. `BIFROST_JIT_DUMP` is useless on a game (printing the dump
dominates the run). `BIFROST_CLASS_PROF` in the game process names the interpreter's fallback words. Shares are of dispatched uops:
`cnt_ctl=1` counts uops, so a `jmp [mem]` (two uops) is sampled twice as often as a `mov`.

**Zenless Zone Zero** (5.47 M samples): generated code 53.7% of the game process, the emulator's C++ 37.6%. In the C++ the largest function
was `Emulator::exec_simd_imm` at 7.0%: the interpreter running `sqrshrun v.8b, v.8h, #7` (about 20 M executions in the sampled windows, the
pixel conversion of the CRI Mana video decoder), about 11% with the interpreter's other entry points, since fixed
([native lowering](#saturating-narrowing-shifts-are-native-2026-11-23)); texture transcoding (ASTC to BC7) 6.7%. Of the generated-code uops, guest
state traffic is 24% (GPR loads and stores 13.9, vector 3.4, other cpu fields 3.8, PC 1.9, NZCV 1.0), guards 10.3, flag packing 7.2, chain
jumps 6.5, register copies 2.1. By block size most ops are in long blocks: 53% in blocks of 8 or more guest instructions (state 15%), 30% in 4 to 7
(24%), 17% in 1 to 3 (state 31% plus chaining 17%). A rebuilt runtime took 105 s before the game started; see the
[changelog](../../../../Docs/Project/CHANGELOG.md).

**Umamusume Global** (5.25 M samples): generated code 83%, the emulator's C++ 12% (no interpreter function above 0.3%). Uops: integer ALU and
other 29.7, guards 10.5, guest memory 8.5, GPR state loads and stores 15.2 (all state traffic about 23), address arithmetic 7.9, chain jumps
6.3, copies 3.0, flag packing 2.9; FP and SIMD in total about 4%. 35% of the uops are in blocks of 1 to 3 guest instructions (state 29%, chaining
14%). Threads: `UnityMain` 34.8%, the thread named `games.umamusume` 34.8% (the name of the protector thread found earlier; not re-checked),
`UnityGfxDeviceW` 10.8%. The game caps itself at 30 FPS.

Umamusume's block boundaries, dynamic (multi-threaded code never patches instructions: an exit is `movabs r11, CELL; jmp [r11]`, the cell
holds the target's chain entry; an edge's weight is the samples on its `jmp`, halved for the two uops). Direct chained edges are 1.93% of uops
and their exit pair 5.8%; the stores before those exits are 0.57% and the loads at the targets' entries 4.78%, of which 49% (2.3%) are
redundant because the value is still in a host register (2.0% with at most four registers per edge); dead stores are about 0. Edges whose
target has one dominant chained predecessor are 1.58% of uops; merging them would save up to 6.6% (the exit pair and the redundant loads;
the targets' calls and indirect entries are not measured). Guest-register stores are 8.4% of uops but only 0.57% sit at exits, so about 9% are
stores inside blocks. The exact MT preemption poll (seven instructions) is 1.5%. Most-moved registers: `x0` to `x3`, `x19` to `x22`, `sp`,
`x30`, NZCV. An extrapolation from the epoch compare alone gave 16% for the poll; counting the whole sequence gives 1.5%, because the compare
also occurs in other sequences.

**Game-style kernels** (nine kernels reconstructed in one source, built with gcc `-O3` for AArch64 and for x86-64-v3, so not comparable with the
earlier clang set; one pinned core): host instructions per guest instruction 3.3 (hash), 4.9 (vm), 6.3 (audio mix), 7.6 (collide), 8.6 (particles),
9.9 (cull), 10.0 (anim), 10.3 (skinning), 10.5 (4x4 matmul). Wall time against native: 4.8 times on average (1.4 to 14.6), QEMU user mode 14.3
times (2.6 to 59.5), so the JIT is about 3 times faster than QEMU (1.4 to 6.9). In the four slowest, SIMD/FP moves and zeroing are 28-36% of
the generated ops, vector state loads and stores 15-21%, NaN checks 11-14%, FP math 5-7%.

Not measured: gameplay, a second run, frame times, the targets' non-chained entries, the cost of the changes proposed here.

## Saturating narrowing shifts are native (2026-11-23)

Chosen from a profile of Zenless Zone Zero (IBS op sampling of the game process, generated code read from its memory at 62 s
of a 90 s unattended run): 53.7% of the process was generated code, 37.6% the emulator's own C++, and the biggest
function in that C++ was `Emulator::exec_simd_imm` at 7.0% of all samples, with the interpreter's other SIMD/FP
entry points bringing the fallback total to about 11%. `BIFROST_CLASS_PROF` named the instruction: `sqrshrun v.8b, v.8h,
#7` and its `2` form, about 20 million executions in the sampled windows (the pixel conversion of the game's CRI Mana video
decoder). The translator sent the whole family to `CALL_INTERP`, with a comment that native lowering was "disabled until
rounding overflow and FPSR.QC are implemented correctly". Mechanism: [the guide](JIT-guide-2.0.0-beta.3.md#saturating-narrowing-shifts).

Measured: a loop of `sqrshrun`, `sqrshrun2` and two `add`s (20,000,000 iterations, one pinned core, checksum and QC equal to QEMU's):
4.22 s with the interpreter fallback, 0.09 s native, about 47 times faster on that loop. `jit_shrn_sat` runs 32,257 checks
(6 subops, 56 shifts across the three source widths, both halves, aliasing, boundary and random lanes) with the JIT, the
interpreter and QEMU: all agree; the old JIT also passes (it interprets). Mutants fail it: no QC update (3,176 failures), no
rounding add (2,802). `jit_simd_sat_narrow` (672 checks), the 106 JIT-named unit fixtures and `verify_jit.sh` (112 differential fixtures, 12 threaded oracle runs) pass. On
`jit_simd_sat_narrow` the interpreter-executed instructions drop from 576 to 192, the 64-bit-source forms that remain.

The game afterwards (one unattended run, BIFROST_PROF sampler): the share of samples in the interpreter was 2.6%, 4.1% and 4.9% at 40,
80 and 120 s against 0.4%, 5.5% and 8.5% before (the two runs reach different scenes at slightly different times, so the figures are
only roughly comparable), and `sqrshrun` no longer appears in the interpreter's top words. What is left there, by
`BIFROST_CLASS_PROF`: the exclusive-pair atomics `ldxp`/`stxp`/`ldaxp`/`stlxp` with their `cbnz` retry loops, and scalar
`fmax`/`fmin`.

Not measured: a host without SSE4.1, Tier-2 regions containing the op, the game's picture (no screenshot, so a visual
difference in the video cannot be ruled out beyond the QEMU-matching fixture), 64-bit source lanes (still interpreted: no
packed 64-bit arithmetic shift before AVX-512).

## In-place updates of pinned registers (2026-11-23)

Chosen from a read-only profile of the same day (CoreMark, busybox gzip, zstd, sort, fib, dispatch, memcpy, matrix; one pinned
core; IBS op sampling classified per host instruction): the generated code runs about 3.5 host instructions per guest
instruction on CoreMark (19.62 G host over 20,000 iterations of 279,918 guest instructions) against about 1.2 for a native
x86 build of the same C (328,013 instructions per iteration, gcc 16.2.1 `-O2`), so the gap is the JIT's instruction count and not
the compiler: the AArch64 guest is the shorter program. 31% of CoreMark's executed ops are in eight self-loop blocks. Reading the
hottest, `matrix_mul_matrix` (guest 0x401de0, 8 ARM instructions, 29 host per iteration against 10 in the native loop):
8 register copies, 3 loop-invariant state loads (only R12-R15 are pins), 3 dead-looking state stores and 4 guard instructions.
Mechanism: [the guide](../JIT.md#loop-pins).

Microbenchmark (the 29 executed instructions transcribed into an inline-asm harness with hand-optimised variants of the same
dataflow, results compared, one pinned core, median of 16 loop alignments because placement alone moved a variant by 15 to
20%; ns per 16-iteration visit, A 18.5):

| Variant | Change vs A |
|---|---|
| everything fixed (no copies, no dead stores, invariants in registers) | -26% |
| copies fixed (reads from the pin, results in place) | -21% |
| state traffic fixed (3 invariant loads, 3 stores) | -18% |
| dead stores only | -6% |
| write side only / read side only | -6.5% / -4% |
| two extra pins for x20 and x21 (RSI/RDI), stores and copies kept | +0.5% |
| chains updated in place, side copies kept | -12% |
| exactly what the JIT now emits (chains in place, one side copy of the new counter) | -6.7% |

The loop is bound by instruction dispatch (about 5.7 instructions per cycle), so each removed instruction is about 3.5% of it,
and the pieces are not additive. One extra `mov` was worth 5 points.

Result of the change (new binary against the previous one, alternating runs, one pinned core, host counters): CoreMark 40,000
iterations, 15 pairs: 16,681 to 16,821 it/s (+0.8% median, +0.4% mean; the stdev of one run is 1.1 to 1.5%), instructions -1.8%,
cycles -0.8%, fewer cycles in 10 of 15 pairs. busybox gzip of 6.7 MB: cycles -1.3% (12 of 15 pairs). `bench_mips` -4.7%
instructions, cycles +0.1%. `bench_sort`, zstd and `bench_fib` within noise (no pinned counter loops). The code is correct on
`jit_pin_inplace`, the 103 JIT-named unit fixtures and 65 toybox/real-world tests; gzip and zstd output is byte-identical. Not
measured: a game, the Android runtime, Tier-2 (it keeps its own allocator), a second machine. `make verify` cannot cover this: it
sets `BIFROST_JIT_VERIFY`, which turns pinning off.

Rejected, do not repeat: a non-owning register alias for the `LOAD_REG` copy (the allocator holds `reg_vreg_[vreg_home_[v]] == v`
in about 55 places and `drop_vreg` reports a violation); renaming operands to architectural vregs (x0 is vreg 0, the IR's "no
operand"); more pins in RSI/RDI (not callee-saved, so a block with any C-call slow path would clobber them, and the measured gain
alone is zero). Left: a reader of the new value after the update still takes a copy (the single cheapest further step, about 5
points on this loop), the three invariant loads and the stores of `x5`/`x6` (not pin candidates: written before read).

## Host-native memcpy, memmove and memset (2026-11-16)

Chosen from the game profile of the same day: in Minecraft Weekend the hottest translated block was the guest's `memset`
(a 64-byte `stp q0,q0` loop, about 19% of the translated-code samples, about 8% of the process). The mechanism and its
contract are in [the guide](../JIT.md#host-native-memcpy-memmove-memset-and-inflate).

Microbenchmark (a static musl guest calling the three routines through function pointers, one pinned core, Ryzen 7
5800X3D, nanoseconds per call, native path off -> on; `BIFROST_NO_NATIVE_LIBC=1` is the off column):

| Size | memset | memcpy | memmove |
|---|---|---|---|
| 512 B | 37 -> 35 | 43 -> 41 | 33 -> 40 |
| 1 KiB | 63 -> 34 | 77 -> 42 | 49 -> 42 |
| 2 KiB | 118 -> 43 | 146 -> 48 | 93 -> 47 |
| 4 KiB | 232 -> 58 | 283 -> 65 | 170 -> 63 |
| 16 KiB | 1,702 -> 149 | 1,117 -> 198 | 633 -> 156 |
| 64 KiB | 6,907 -> 532 | 4,393 -> 1,027 | 2,490 -> 779 |
| 1 MiB | 115,561 -> 10,587 | 68,899 -> 19,460 | 40,495 -> 11,210 |

The "on" figures come from two runs: 4 KiB and up from a build with a 4 KiB threshold, 512 B to 2 KiB from one with a
256-byte threshold (the native path costs the same whatever the threshold; the shipped 1 KiB build was not re-benchmarked).
The exit and the call cost about 33 ns, so 512 bytes is parity (memmove loses 7 ns) and the threshold is 1 KiB. Contents are
identical either way (`check=5184` in both runs). Rejected: the first guess of 4 KiB, which would have left 1 to 4 KiB calls
(up to 2.7x slower than the native path) on the guest routine.

Tests: `jit_native_libc` (2,879 checks) passes under the JIT with the native path on (853 calls, 72.7 MB), off, the
interpreter and differential replay, as a static musl binary and as a dynamic glibc binary (ifunc-resolved, the same 853
calls); `test_native_libc_mt` (3,000 checks on five threads, 3,750 native calls, 462 MB); both also pass on QEMU
(qemu-aarch64) as the reference. `make verify` passes (109 differential fixtures, 12 threaded oracle runs), as do the
toybox and real-world programs (65), and the JIT-named, dynamic-linking, exec, fork and thread tests (146 of 147; the one
failure, `jit_mt_publication`, timed out at 120 s while building its host library with the machine loaded by a game, and
passes alone in 2 s).

Not measured: a game. The Minecraft Weekend effect (frames in a fixed time, the `memset` share of a profile) was left for
an idle machine, so the 8% is the profile's share of the guest `memset`, not a result. Not covered: stripped libcs and
static executables, programs started by `execve` that use the guest `ld.so`, and a concurrent unmap or protect of a range
inside a native call (a host fault, where the guest routine would fault at its own address).

Android, the same day. Bionic's libc is linked by `linker64`, so the `DynamicLinker` never sees its symbols, but the pinned
runtime's `libc.so` keeps its `.symtab`: `memset` is a plain function and `memcpy`/`memmove` are ifuncs whose targets
(`__memcpy_aarch64`, `__memcpy_aarch64_simd`, `__memmove_aarch64` and the `_simd` one; the plain ones share an address) are
local symbols. `Memory::map_file` now calls an exec-map hook; for a libc-named file `register_mapped_routines` reads the file,
takes the load base from the program header the mapping starts in (Bionic's text segment is at 0x43000, base = address -
0x43000), records the routines in that segment and checks 32 bytes of each against guest memory first. Rejected: parsing at
translation time (a per-block lookup on a hot path), hooking the guest `mmap` syscall (several branches, one `map_file`
behind all of them), and guessing the base from `addr - offset` (wrong for a later segment, and a wrong base would turn
unrelated code into a `memset`). `android_bionic_memory` (410 checks, built against the real `libc.so`, run through
`linker64`) passes with 414 native calls and 39.8 MB moved, and with the path off and under the interpreter with none;
`make verify` passes (109 differential fixtures, 12 threaded oracles), as do the memory, mmap, dynamic-linking, exec, fork,
thread and JIT tests (116 of 117; `jit_mt_publication` timed out at 120 s building its host library with a game running,
and passes alone in 2 s) and the pinned `test_android_bionic.sh` in every mode (JIT, interpreter, Tier 2). Not run: an
Android app.

## One jump per loop iteration and one check per repeated access (2026-11-16)

Chosen from the CoreMark profile of the same day (16,300 iterations/s, 199.83 G host instructions, IPC 3.77; chain jumps
8.1% and bounds guards 14.2% of executed block ops on 2026-11-11). The hot `core_bench_list` reversal loop
(`mov x19,x3; ldr x3,[x19]; str x4,[x19]; mov x4,x19; cbnz x3`) showed both: two identical `cmp reg,[gate]; jae` and a back
edge of `jne L; jmp exit; L: jmp <slot>`.

- Covered guards: `scan_covered_guards` (Tier-1 only) marks a `LOAD_MEM`/`STORE_MEM` whose base value, offset and a width no
  larger an earlier access in the block already guarded; `compile_guarded_mem` then emits no compare, scratch register or
  software page checks, and `flush_deferred_guards` emits only the fault exit for it. The access stays a registered fault
  site. Not covered: another base value or offset, a wider second access, a block with `BRCOND_SKIP`, anything but
  straight-line scalar ops between, a pair half at another offset, an acquire load's alignment check.
- Back edge: the `jcc` is retargeted when the slot is patched. Considered and not built (reasoned, not tried): emitting the
  taken path first so the slot follows the `jcc` (the fall-through code consumes allocator and flag state before the taken
  path, and moving emitted bytes would break recorded offsets); skipping the retarget in verify mode (verify would then test
  another layout than production runs).

CoreMark, 200,000 iterations, one pinned core, three interleaved rounds against the build before the change, every CRC valid
(`crcfinal` 0x4983): host instructions 199.83 G -> 193.51 G (-3.2%, repeats to four digits), branches 42.58 G -> 38.26 G
(-10.2%), cycles 53.29 G -> 52.81 G (median, -0.9%), 16,411 -> 16,559 iterations/s (median, +0.9%). The split between the two
changes was not measured. Cycles move by up to +-15% with code placement alone (see Measuring JIT changes), so the -0.9%
cycles and +0.9% iterations/s are not shown to be more than placement noise; the instruction and branch counts are exact.

Tests: `jit_guard_stubs` gained the pair cases (4,473 checks, gate open and closed, JIT and interpreter). A mutation check
(the scan ignoring offset and width) fails exactly the two shapes that must keep their check. `make verify` passes (108
differential fixtures, 12 threaded oracle runs), as do `test_jit_disk_cache.sh`, `test_jit_cache.sh` and
`test_jit_generations.sh`. Not run: game workloads, MT code (its back edge is unchanged), Tier-2 regions, the full unit
category, and a machine other than the Ryzen 7 5800X3D.

## A fork child keeps the JIT (2026-11-11)

A fork child used to run interpreted: `fork_guest` abandoned the inherited JIT, whose block-table and compile locks
another thread might hold, until an `execve` gave the new image a fresh one. That is right for `sh -c cmd`, but a
Zygote child never execs, so every app or helper forked from a warm runtime would have run 100 times slower.

- `fork_guest` adds every live instance's locks to the set it takes all or none before the host `fork()`
  (`FrostJIT::try_lock_for_fork`: the block table's read/write lock, the compile and compile-invalidation locks, and
  each Tier-2 trial's lock). Holding them, no other thread is translating, publishing or invalidating, so the child's
  copy of the tables is consistent.
- The child re-creates those locks (a read/write lock copies its count of waiting writers, which no thread there clears,
  as `Memory::reset_mutex_in_fork_child` handles for guest memory) and restarts the preemption ticker when the JIT is
  MT: MT chained code returns to the dispatcher only when the epoch moves, so without it a child spinning in a loop
  never takes a signal. The code buffer is a private anonymous mapping, so parent and child extend and patch their own
  copies.
- The old path stays for what cannot be held: the 3 s lock deadline, and per-thread JITs (`BIFROST_NO_SHARED_JIT`),
  which belong to threads the child does not have.

`Tests/Unit/test_fork_jit.c`: a child runs its parent's warmed loop in 0.0051 s against the parent's 0.0050 s (HEAD's
child: 0.57 s, interpreted, so the test's 4x bound fails there); a child of a multi-threaded parent takes SIGALRM in a
tight loop (with the ticker restart removed it hangs), starts a thread and forks again. The fork, exec and pty
regressions (`test_fork_threads`, `test_fork_lock_contention`, `test_exec_mt`, `test_forkpty`, `test_exec_jit.sh`,
`test_fork_exec_memory.sh`, `test_fork_stuck_report.sh`) pass.

## Tier-2 exits that chain, exit-rate feedback and profiler costs (2026-11-11)

A profile of the game-kernel set with `BIFROST_TIER2=1` found that a kept region could cost more than it saved.

- **Region exits always get a cell.** A single-thread region created its exit cell only when the target already had a
  translation, and left through the dispatcher otherwise, for the region's life. Targets on the declined trace next to it
  were being settled (retired and rebuilt) when the region compiled, so the particles region's three side exits all
  returned to C++: 283,220 dispatches over 303 frames against 2,012 on Tier-1. The cell is now created anyway; an empty one
  leaves as before, and translating the target fills it (`chain_back_references`). MT regions always had cells. Particles
  then ran 8,946 dispatches and, per frame at steady state (difference of 200 and 1,200 frames, one pinned core), 7.7% fewer
  cycles and 2.6% fewer instructions than Tier-1, where it had been even in cycles and +4.7% in instructions.
- **Feedback compares exit rates** (rule above, under Tier-2 loop discovery). The trial was right for particles' early
  frames, where almost no particle bounced (16 exits in 128,000 iterations); the rule re-trials a region whose exit rate
  outgrows its trial's. A floor of one exit in 64 retired particles once its bounce rate rose: the new trial picked the
  other rotation of the loop (head `0x4020c8`), which loses, so one run ended in Tier-1. At one in 16, particles keeps
  its region in every run. `jit_tier2_feedback` checks that a steady exit every fourth iteration retires (the old rule kept
  it) and that one in forty does not.
- **Statistics:** the `BIFROST_STATS_PERIOD` line summed only the current JIT generation, so replacing a full code cache made
  its deltas wrap (`18446744073709... new blocks`); it sums every generation now, and a total that still falls (exec, an
  exiting per-thread JIT) prints the new total instead of wrapping. `BIFROST_PROF` no longer re-sorts its block table at
  every thread exit (see Where host time goes).

Game kernels, steady state Tier-2 against Tier-1, all checksums equal to native: instructions per frame particles -1.4%,
collide -7.4% (both keep a region), the other seven within 0.1%; cycles of those seven moved -22% to +31% with identical
instruction counts, which is code placement. CoreMark 200,000: crcfinal 0x4983, Tier-2 keeps four or five regions and runs
197.4-197.7 G host instructions against 199.8 G (-1.1 to -1.2%, as before this change), cycles -2.6% and -3.2% in two
pairs. Checked: `make verify` (106 differential fixtures, 11 threaded oracle runs), the five `test_jit_tier2_*` scripts, the
`jit_`/`tier2` unit entries with Tier-1 (48 pass) and Tier-2 (47 pass; `jit_disk_cache` fails by design). No game was run with
Tier-2.

Not done: loops whose iterations take different arms (cull, survival 0.16-0.37), loops with an inner loop (skinning) and
dispatch loops (vm) are still declined. Admitting them needs regions with internal joins, not a longer linear trace: each
join must be a commit point on both incoming edges, the planner's forwarding and LICM need a barrier there (cull's hot path
sets `w12 = 1` before a join that the culled path reaches with 0), and off-path blocks need their own trial baselines.
Raising the eight-block cap alone admits none of the measured kernels. Tier-2 still spends about 20 M cycles per run on
compiles and trials before it pays.

## Tier-2 through calls and returns (2026-11-11)

Under chain-skip a guest `BL` is a jump that sets X30 and `RET` an indirect exit, and Tier-2 stopped at both: a BL ended the
trace as an unsupported terminator, and a trace ending in RET was refused (its `BR` counted as a call). CoreMark's `crcu32`
(GCC inlined `crc16` and `crcu8` into it: 201 instructions in seven blocks) and `core_bench_state`'s caller loops stopped there.

- **A RET can end a region.** Its block keeps the `BR`; the side exit is `Tier2Trace::kDynamicExit` with the register in
  `dynamic_exit_reg`. The fall-through exit commits every vreg, pin and flag, loads the register's committed value into RAX,
  stores `cpu.pc` and tries Tier-1's indirect-branch probe (`emit_indirect_branch_probe`) before the shared exit tail. The
  planner no longer counts that final `BR` as a call, so such a region keeps pins and chain-skip.
- **The walker follows a BL into its callee** like a direct jump, pushing the return address (at most four deep). A RET that
  matches the top becomes `IMM ret; XOR t = xN ^ ret; BRCOND_ZERO t != 0`: a flag-neutral guard whose taken edge is a dynamic
  exit through xN, while the trace continues at the return address (`follows_taken`, `hot_successor`). A callee already in the
  trace, or deeper nesting, ends the trace with a static exit into it.
- **Trace blocks end where the published Tier-1 block does.** Tier-1 splits a block at every block start compiled since; a
  RET that sometimes returns past its call site creates one, and a trace block spanning it had no matching baseline, so the
  trial was declined.
- `BIFROST_NO_CALLREGION=1` turns all of this off, as it already did native call regions. `test_jit_tier2_measure.sh` and
  `test_jit_tier2_feedback.sh` set it: their single-head scenarios end in RET, which now forms its own neighbouring region.
- `BIFROST_TIER2_TRACE_VERBOSE` also names the previously silent outcomes: an unprofiled retry, a baseline mismatch, an
  unusable trace and a compiler refusal.

`Tests/Unit/jit_tier2_calls.c` (suite entry `tier2_calls`, run with `BIFROST_TIER2=1`) checks a loop whose callee moves its
return address every 1024th call (the guard must leave through X30), nested calls, the same callee twice per iteration and a
branchy leaf; it passes under QEMU, on Tier-1 and with Tier-2, where the guard loop's region is kept at 0.69 of Tier-1's time.

CoreMark, one pinned core, 200,000 iterations, Tier-2 against Tier-1 on the same build: the two CRC regions ending in RET are
kept (`crcu32` 0.86, `0x403404` 0.93, twelve wins each) with the list region and `0x401d70`; 197.51 G host instructions against
199.83 G (-1.2%); three alternating pairs ran 0.7%, 1.4% and 2.9% more iterations per second (cycles -0.8 to -2.3%), each
inside the placement range, so a small gain rather than a measured one. `core_state_transition` still gains nothing: it loops
over each token's characters, so a trace through the call meets a back-edge that is not the head. All CRCs match Tier-1.
Checked: the five `test_jit_tier2_*` scripts, the 47 `jit_`/`tier2` unit tests in both modes (`jit_disk_cache` fails under
Tier-2 by design) and `make verify` (106 differential fixtures). No game was run with Tier-2.

## Tier-2 without a Tier-1 tax, and leaner region code (2026-11-11)

`BIFROST_TIER2=1` made CoreMark slower although it kept no region: 219.37 G host instructions against 199.83 G (+9.8%),
cycles +8.6%. An IBS sample put the difference in the PC store before every chain slot (6.5% of executed ops, plus its
`mov eax, pc`): Tier-2 switched `defer_pc_store` off for all code because the trial wrapper's tails returned `cpu.pc`.

- **The PC store follows the chain slot under Tier-2 too.** The wrapper stands for one head, so its three tails (quota,
  nested trial, cold chain entry) store that head's PC instead of reading `cpu.pc`. A region's chain entry stores its head PC
  once per entry (helpers in the region may read it); the back-edge jumps past it. `defer_pc_store()` is chain-skip alone.
- **Every constituent of a region whose trial does not start is settled.** The fired path disables the counters of all trace
  blocks, but a failure before the trial starts settled only the head, so the others kept their edge profiles and the
  PC-storing chain entry their fire call needs, for the rest of the run.
- **Stale block boundaries are refreshed, not given up on.** Tier-1 ends a block where another block starts, so a block
  compiled before its neighbour can no longer be reproduced: CoreMark's `0x401f80` translates to one instruction once
  `0x401f84` has its own block, not the twelve its trace holds, and the trial's sampling copy failed on every attempt. That
  head and the stale block are now retranslated at the current boundaries without being settled
  (`tier2_refresh_queue_`, at most twice per head through `tier2_retrains_`), so the head fires again with a current trace;
  the other constituents are settled.
- **Trials decide from longer, cheaper windows.** See the trial timing description below: CLOCK_MONOTONIC instead of the
  thread CPU clock, 100 us pools instead of 10 us, twelve pairs with nine wins instead of eight with six.
- **Region code.** W-form fusion and the one-instruction `LDRSB/LDRSH/LDRSW` run in regions as in Tier-1
  (`scan_w32_and_sext_loads`, one pre-scan for both; `fp_load_`, `lazy_load_` and `scaled_add_` stay Tier-1-only because
  they need its per-op materializers). `CBZ`/`CBNZ`/`TBZ`/`TBNZ` terminals test the operand where it is held: they copied it
  into RAX first, and `TBZ` used `BTS` on the copy. Region exits store the PC once instead of twice.

CoreMark, one pinned core, same build, 200,000 iterations: Tier-1 is unchanged (199.83 G host instructions). Before the trial
changes Tier-2 executed +0.6% (counters of lukewarm blocks and trial runs) and kept no region; after them it keeps the
list-search region (`0x400f58`, two blocks, about 18 host operations per iteration against Tier-1's 27) in every run
(medians 0.89 to 0.95, 11 or 12 of 12 wins) and rejects `0x401010` (1.05 to 1.06, no wins), where the old rule flipped
between runs. Tier-2 then executes 197.70 G (-1.1% against Tier-1); its cycles were +2.9% and -0.8% in two runs, inside the
placement range measured below, so no speedup is claimed. The loop chases a linked list, so it runs close to load latency and
fewer operations buy little; that is an inference from the ratios, not a measured latency. The matrix inner loop stays outside Tier-2's reach: it is a single block (trials need two).

Checked: the five `test_jit_tier2_*` scripts, the 45 `jit_` unit tests with and without `BIFROST_TIER2=1` (`jit_disk_cache`
fails under Tier-2 by design: the persistent cache is off then), `make verify` (105 differential fixtures, 11 threaded
oracle runs) and CoreMark's CRCs in both modes. No game was run with Tier-2.

## CCMP and CCMN leave their flags in the host (2026-11-10)

`CCMP`/`CCMN` moved both operands into RAX and RCX (stack spills when other values lived there), flushed RDX, and on either path
stored NZCV to `cpu.nzcv_host`, so the `b.cond` after it tested memory. Now the operands stay where the allocator holds them and a
constant second operand (`#imm`) folds into the instruction; the fold-lookahead skips its `mov`. The condition is read from the host
flags, from one bit of `cpu.nzcv_host` (EQ/NE/CS/CC/MI/PL/VS/VC with the flags in memory, as `BRCOND` does) or through a reload
that clobbers only RAX. The true path is `cmp` (`CCMN`: `mov` + `add` into a scratch register); the false path sets the
immediate NZCV in the host flags with `mov eax, image; add al, 0x7f; sahf`, inside `push rax`/`pop rax` when RAX holds a value.
Both paths leave the flags live in the host, in the op's carry convention, and store nothing. AL and NV always compare: the old
emitter mapped them to `je`, so `ccmp ..., al` used the immediate whenever Z was clear (compilers do not emit that form).

The hash-map kernel's probe loop (`cmp w14, #0; ccmp w14, w11, #4, ne; b.eq`) ran 9.1% fewer host instructions per frame
(1.473M to 1.339M). Its cycles fell 17.5% in one pinned run per build, inside the ±15% placement range below, so that figure
is not established. Kernels without `ccmp` in their loops are unchanged. `jit_ccmp`'s table covers every condition with the
incoming flags in memory, from `cmp` and from `cmn`, both ops and widths, register, immediate and XZR operands, against a C model
that also passes under QEMU, read back by all fourteen `cset` conditions, `b.hi`, `mrs` and the operand registers.

## Guest register traffic and flag windows: measured, not merged (2026-11-10)

On the integer kernels guest register loads and stores are 20-27% of the ops executed in translated code. Most are block
entry loads and live-out stores, which only cross-block allocation would remove. Two smaller sources were found:

- An x86 ALU instruction (`and`, shifts, `xor`, register `sub`) between a compare and its `b.cond` writes EFLAGS, so codegen
  packs the live flags (`push; lahf; seto; mov; pop`) and the branch tests memory. 337 of 4,938 setter-to-consumer pairs in the
  game kernels and CoreMark have one. An IR pass that hoists such pure scratch computations above the setter (stashed, not
  merged) removes it: the bytecode-VM kernel's hottest block went from 16 to 7 host instructions, -6% instructions overall,
  but averaged over 16 code placements its cycles moved -1%, within noise.
- `CCMP` forced its operands into RAX/RCX (three stack spills in the hash kernel) and packed its flags to memory for the
  following branch. Changed since: see the section above.

Code placement alone moves these kernels' cycles by up to ±15% (the hash kernel: 398k to 527k cycles per frame for identical
code at 16 offsets of the code buffer). Compare builds over several placements before trusting a single-digit cycle change.

## One 16-byte slot per vector register (2026-11-10)

The CPU kept SIMD&FP registers as two arrays, `v_lo[32]` (bits 63:0) and `v_hi[32]` (bits 127:64), so moving a whole
register between memory and an XMM took two instructions (`movsd`/`movq` + `movhpd`). The vector cache's reload went further:
a 16-byte `movups` from `v_lo[n]` (which also read `v_lo[n+1]`) and a `movhpd` that replaced the wrong half. That load spans two
earlier 8-byte stores, which store forwarding cannot serve.

`CPU::v[32]` is now `struct VReg { uint64_t lo, hi; }`, 16-byte aligned, at the same offset and size, so nothing after it moved.
Generated code addresses `vlo_off(n)`/`vhi_off(n)` and moves a whole register with one `movups` (`load_v16`/`store_v16`): the
vector cache's reloads and writebacks, `load_vec`/`store_vec`, the Q forms of the FP vector helpers, LD2-LD4/ST2-ST4 and the
uncached 16-byte guarded access. The lo-only scalar FP cache still stores 8 bytes: its XMM does not hold `v_hi`. Element
offsets are `vlo_off(n) + byte`. C++ reads `cpu.v[n].lo`/`.hi`; whole-state copies are one `memcpy` of `v`.

Cycles per frame against the previous commit (best of two runs, pinned): skinning -42%, anim -35% (both -9.5% host
instructions); the scalar and integer kernels are unchanged within noise. No game was measured.

## Scalar FP loads into cached XMMs and cheaper scalar results (2026-11-10)

An IBS sample of the engine-shaped kernels (ops inside translated code, each classified by operand pattern) found real
FP arithmetic at only 2-6% of executed ops in the FP kernels; XMM copies were 14-21%, `v_lo`/`v_hi` traffic 5-24%,
`pxor` zeroing 3-13% and NaN checks 4-10%. Two changes take the cheap part:

- **`LDR S/D` loads into the XMM.** It was a guarded GPR load, `movq xmm, gpr` and a `v_hi` zero store. A 4- or 8-byte
  `LOAD_MEM` read only by the next `FMOV_G2F` (`fp_load_`) is now `movss`/`movsd xmm, [mem]` into the register's cached
  XMM; the `FMOV_G2F` emits nothing. The access is a registered fault site and the slot is claimed before the guard
  captures its layout, so a fault leaves the XMM untouched and the exit sees the state before the load.
- **Scalar results.** A single result reached its cached XMM as `pxor t; movss t, x; movaps xd, t`; it is now
  `xorps xd, xd; movss xd, x`, and a double result `movq xd, x` instead of a merging `movsd`, so in the vector cache
  (where the XMM holds `v_hi`) the following zero of bits 127:64 is dropped.

Not changed, measured: storing the `v_hi` zero as `mov qword [hi], 0` instead of `pxor; movsd` is one instruction fewer
but made cull and collide about 30% slower in cycles (cause not established). NaN checks were left alone: dropping one
exactly needs a result that cannot be NaN or whose payload nothing can observe, and in the five FP kernels 3 of 277 checked
ops qualify (results that are only compared still meet a load, which can fault, before they are overwritten).

Against the previous commit (best of two runs, 350 minus 50 frames, pinned): host instructions -5.4% skinning, -5.9%
particles and audiomix, -7.3% cull, -5.8% collide; cycles -6.3% audiomix, -2.4% cull, -2.3% collide, -1.1% skinning,
particles unchanged. No game was measured.

## NZCV stored as the `lahf` image (2026-11-10)

`cpu.pstate` held NZCV in the architectural layout (N=31, Z=30, C=29, V=28) plus a JIT carry-convention bit 27. Every exit
with live flags packed host RFLAGS into it with seven instructions (`lahf; seto al; and; imul; and; xor; mov`), and every
block that needed them back in RFLAGS rebuilt them with fifteen. `nzcv_dead_in` only removes the pack when the successor
rewrites the flags before anything can fault, and most successors start with a load, which can (a guest signal frame must
show the flags of the faulting instruction), so the pack stayed on most edges.

The field is now `CPU::nzcv_host`, the image `lahf; seto al` leaves in AX: N = bit 15, Z = bit 14, bit 8 = x86 CF = NOT ARM
C, V = bit 0, other bits don't-care. A pack is `lahf; seto al; mov [nzcv], eax`, with a `cmc` first when the producer's CF is
the ARM carry (additions, logical ops); a reload is `mov eax, [nzcv]; add al, 0x7f; sahf` and clobbers only RAX. Nothing is
skipped, so faults stay precise. One-flag `BRCOND` tests read the bit in memory (C as "CF bit clear"); the two-flag
pstate arithmetic of 2026-11-08 is gone, since the reload is cheaper. `FP_CMP` and `FCCMP` store constants converted
at compile time (`host_from_arm_nzcv`), and `CCMP` loads one into the host flags; `mrs`/`msr nzcv` convert with one multiply each. C++ reads and writes through
`nzcv()`/`set_nzcv()` (architectural view) and the flag accessors; only save-and-restore code copies the raw value. Signal
frames, ptrace, the GDB stub, the C API and differential verification use the architectural view.

Host instructions (`perf stat -e instructions:u`, one run each, against the build before):

| Program | Before | After | Change |
|---|---|---|---|
| CoreMark, 200,000 iterations | 332.86 G | 311.24 G | -6.5% |
| `bench_fib` | 1.506 G | 1.414 G | -6.1% |
| `bench_sort` | 1.433 G | 1.381 G | -3.6% |
| `bench_dispatch` | 33.66 G | 32.86 G | -2.4% |
| `bench_mips`, `bench_matrix` | | | under 0.1% |

The store is 32 bits wide on purpose: a first version stored AX, and every reader's 32-bit load then missed store forwarding,
which made a bytecode VM kernel 1.8x and a hash kernel 2.4x slower in cycles while executing fewer instructions.

On the engine-shaped kernels of 2026-11-07 (one frame each, cycles per frame from a 350-frame minus a 50-frame run, pinned
to one core, one run each, against the loop-pin build): audio mixing -16%, hash -9%, culling -6%, a bytecode VM -5%,
collision -3%; skinning and particles unchanged within noise; matmul and anim are too short per frame to read. No game was
measured.

`FP_CMP`'s branchy sequence (kept when the compare feeds `fcsel` or anything else that is not a branch or an integer select)
read the `ucomiss` result through `pushfq; pop rax` and tested the bits in RAX. `pushfq` alone was 14.7% of the ops an IBS
sample found in the audio-mixing kernel. It now jumps on PF, CF and ZF directly (`mov` leaves them intact): audio mixing -25%
cycles per frame, particles -12%, the other kernels unchanged.

Following unconditional and compare branches in the dead-flag scan was measured first
and rejected: it would have removed 3-5% of the remaining packs. `jit_flags_exit_dead` section K faults on a successor's first
load after CMP, ADDS and TST and checks the signal frame's NZCV (dropping the `cmc` fails it); `jit_msr_nzcv`, `jit_fcmp_flags`,
`jit_ccmp` and `jit_branch_flags` cover the conversions and the memory tests.

## PC stores behind the chain slot, loop pins and four peepholes (2026-11-10)

A sample of the operations executed inside translated blocks (AMD IBS, `perf record -e ibs_op/cnt_ctl=1,swfilt=1/u` with
`BIFROST_JIT_DUMP=1`, sample addresses mapped onto the dumped blocks and each instruction classified) on CoreMark, `bench_fib`,
`bench_dispatch` and busybox `gzip` and `sort` showed that most of them are bookkeeping, not guest work: guest register loads
and stores 18-24%, bounds guards 11-17%, flag packing at exits 4-17%, the PC store before each chain slot 5-8%, chain jumps
4.5-8.6%. The plain `instructions:u` event skids too far to attribute single instructions; IBS does not. This change takes the
cheap part of that list.

- **The PC store follows the chain slot.** A static chain-skip exit was `mov eax, pc; mov [cpu.pc], rax; slot; frame return`,
  so a patched edge stored a PC nothing read. It is now `slot; mov eax, pc; mov [cpu.pc], rax; frame return`
  (`defer_pc_store`): a patched slot jumps past both instructions, and every other way out of the slot (still unpatched, an
  empty or revoked MT cell, the backward-edge checks) falls into them. An MT backward edge keeps the `mov eax, pc` before its
  slot, which compares RAX with the stop sentinel. Indirect (`ret`/`br`/`blr`) and unchainable exits, the ordinary layout
  (`BIFROST_NO_CHAIN_SKIP=1`) keep the old order. Tier-2 used to keep it as well, until 2026-11-11 (see that section).
- **`cpu.pc` is stale inside a chained block, except where a helper may read it.** C++ helpers called from generated code can
  read `cpu.pc` (the slow memory paths raise a guest signal with it), and until now it held the block's start. A block that
  calls out of generated code therefore publishes a chain entry that stores its own start PC first. Every call emitter sets
  `block_calls_out_`, so this follows what was emitted, not a list. A list of ops whose emitters stay inside generated code only
  decides where the store goes: inline before the plain entry when a call is expected, in a stub after the block (store, then
  a jump to the plain entry) when a call was emitted without being expected. Guarded accesses reach helpers only through exits
  that set the PC themselves, so integer blocks carry no entry store.
- **Loop pins are not stored on every iteration.** `BRCOND` flushed every cached register before its `jcc`, including the
  loop-carried pins of a self-loop, so a `cmp; b.cond` loop stored up to four registers per iteration while a `cbz` loop stored
  none. `flush_all_vregs_but_pins` leaves the pins mapped and dirty in R12-R15, which neither path's flag commit touches; the
  exits write them back. The first attempt miscompiled `jit_fp_ldst_cache` and was backed out. The cause was older than it:
  the pin preload set each pin's mapping without raising `max_vreg_`, and the allocator trusts a mapping only for
  `v <= max_vreg_`, so an op that reads a pin before anything else is allocated (`scvtf s0, w1`, the first instruction of that
  test's entity loop) read `cpu.regs[1]`, which the back-edge no longer kept current: every entity got the same position. A
  `cbz` loop of that shape was already wrong (`jit_selfloop_pins`' sum of 1..1000 came out as 999,001: each iteration
  reconverted the counter's stale value) and a pin in x0 escaped by
  luck. The preload raises `max_vreg_` now. Exits before a pin's rewrite were already safe: fault exits and the FP cold step
  store every mapped architectural register, clean or not.
- **Four peepholes** (Tier-1; each is decided by a pre-scan and re-checked by the emitter):
  `LDRSB`/`LDRSH`/`LDRSW` are one sign-extending load instead of `movzx` + `movsx` (`sext_load_`); `sxtb`/`sxth`/`sxtw` through
  `SBFM` are one `movsx`/`movsxd` instead of a shift pair; a 64-bit `lsl #1..3` read only by the next `ADD` becomes that
  `lea`'s index scale (`scaled_add_`, one `LOAD_REG` may sit between them, as the translator emits for `[xN, xM, lsl #s]`); and
  a register read only as the second operand of the following `CMP` is `cmp r, [cpu.regs]` (`lazy_load_`). The last two leave
  a value unmaterialized for one op; `materialize_scaled` and `materialize_lazy_load` emit the original instruction for any
  consumer that does not fold it, and the Tier-1 loop calls them before every other op.
- **Compile time.** The kill-list scan walked all 4,096 vreg slots for every block; it stops at the highest vreg the block
  uses. That loop was about half of `translate_block`'s own time in a busybox shell run (17 microseconds per block).

Host instructions executed (`perf stat -e instructions:u`, one run each, same machine and session, the build before this
change against the build with it):

| Program | Before | After | Change |
|---|---|---|---|
| CoreMark, 20,000 iterations | 24.60 G | 21.66 G | -11.9% |
| `bench_mips` | 2.519 G | 2.211 G | -12.2% |
| `bench_sort` | 1.521 G | 1.433 G | -5.8% |
| `bench_fib` | 1.589 G | 1.506 G | -5.2% |
| `bench_dispatch` | 34.86 G | 33.66 G | -3.5% |

These are instruction counts, which repeat to four digits; run times were not compared (single-run cycle counts moved by less
than their noise except CoreMark, about -4%). Emitted code is 43.8 bytes per guest instruction on CoreMark against 43.6. No
game, multithreaded workload or FP kernel was measured.

The pin part alone, re-measured after its fix against the build that had backed it out (same method): `bench_mips` 2.609 G to
2.309 G (-11.5%), `bench_matrix` -4.2%, the 200,000-iteration CoreMark run -1.5% per iteration (its iterations per second did
not move beyond noise), `bench_sort` and `bench_dispatch` unchanged.

Still open from the same sample, largest first: flag packing at exits (the dead-flag scan stops at the first load, so a loop
whose blocks each start with a load packs seven instructions on every edge), one bounds check per access even for runs of
same-base stack accesses, guest-state stores overwritten later in the block, the 17-instruction indirect-branch probe, copies to
and from pinned registers, and the `movabs` of the window base on every chain entry.

## CoreMark and benchmark re-measurement (2026-11-23)

The README's performance figures, measured again with the November 8 method and two changes: every run is pinned to one core
(`taskset -c 5`), and the count is 200,000 iterations, because the current build at 160,000 would run under CoreMark's ten-second
minimum. `Tests/Unit/coremark.elf` as `coremark.elf 0 0 0 200000`, one warmup and three measured runs interleaved across the four
binaries, every run with the expected CRCs (`crclist` 0xe714, `crcmatrix` 0x1fd7, `crcstate` 0x8e3a, `crcfinal` 0x4983, the value
QEMU prints at this count). The CPU governor was `performance` with boost on (`/sys`), and the runs started after the 1-minute load
average had fallen below 1.0 (it then sat near 1.0: the benchmark itself). Each bifrost-emu binary was built from `git archive` in a
temporary directory (the shipped one with `USE_SDL2=1 USE_THUNK_GL=1`, the headless ones with
`USE_SDL2=0 USE_SDL3=0 USE_THUNK_GL=0 USE_MEDIA=0`), so no shared build was replaced.

| Build | Runs (iterations/s) | Median |
|---|---|---|
| tree at `68a384ca`, shipped SDL/GL build | 16,880 / 16,913 / 16,828 | 16,880 |
| same source, headless build | 16,810 / 16,889 / 16,919 | 16,889 |
| 2.0.0-alpha.2 release commit (`556557b0`), headless build | 12,628 / 12,665 / 12,635 | 12,635 |
| QEMU 11.1.3 user mode | 8,024 / 8,010 / 8,030 | 8,024 |

The shipped build is 2.10 times QEMU; the headless build is 1.34 times alpha.2; the shipped and headless builds differ by 0.1%.
Against November 8 the shipped build is 13% faster (14,874 to 16,880), which fits the 2026-11-10 and 11-11 JIT changes (see the
changelog); the alpha.2 binary measured 12,635 against 12,711 then, 0.6% apart despite the pinning and the higher count.

The `bench_*` table in the README comes from `taskset -c 5 bifrost-emu [--no-jit] Tests/Apps/bench_NAME.elf`, one warmup and three
measured runs per mode on the shipped build, each program's own timer except `bench_mips` (process wall time), medians:

| Program | Interpreter | JIT | Speedup |
|---|---|---|---|
| fib(35) | 7.221 s (7.227 / 7.221 / 7.128) | 0.065 s | 111x |
| memcpy 256 MiB | 185.0 MiB/s | 13,956 MiB/s | 75x |
| qsort 100K ints | 4.350 s | 0.071 s | 61x |
| matrix 256x256 | 12.7 MFLOPS | 1,086 MFLOPS | 86x |
| `bench_mips` | 15.407 s, 51.9 MIPS | 0.178 s, 4,482 MIPS | 86x |

This run used a small harness around the same commands, not `Scripts/Bench/run_benchmarks.py --mode both`, which the November 8 run
used for `bench_mips`; the program output was checked for its `VALID:` line each time. Compared with November 8: the JIT `memcpy`
is 49% faster (9,390 to 13,956 MiB/s; large copies now run the host's routine, commit `7be92eb5`), JIT `fib(35)` is 14% faster
(0.076 to 0.065 s) and JIT `qsort` 7% (0.076 to 0.071 s), and the JIT `matrix` is 4% slower (1,129 to 1,086 MFLOPS), which is one
millisecond of the 31 ms timer. The interpreter figures are 2% to 8% faster (fib 7.35 to 7.22 s, qsort 4.51 to 4.35 s, matrix 11.9
to 12.7 MFLOPS, memcpy 171 to 185 MiB/s, `bench_mips` 51 to 52 MIPS), which this note does not explain.

Limits: one host and one benchmark; the JIT times of the small programs are millisecond-scale. Pinning one core removes scheduler
noise but is a different condition from the unpinned November 8 runs, so the two sets are comparable only loosely (the alpha.2
cross-check above is the evidence they are close). Core 5 read 4,441 MHz after nearly every run and 3,589 MHz after one (the first
shipped-build run of round 1, 16,880 iterations/s, in line with the others). No `BIFROST_TIER2=1` run. CoreMark does not predict
game frame rates.

## CoreMark re-measurement (2026-11-08)

Superseded by the [2026-11-23 re-measurement](#coremark-and-benchmark-re-measurement-2026-11-23); kept as the record of these numbers.

The October 27 method on the same Ryzen 7 5800X3D desktop, now with the CPU governor on `performance` (boost on, checked in
`/sys`). `Tests/Unit/coremark.elf` as `coremark.elf 0 0 0 160000`, one warmup and three measured runs interleaved across the four
binaries, every run with the expected CRCs (`crclist` 0xe714, `crcmatrix` 0x1fd7, `crcstate` 0x8e3a, `crcfinal` 0xa14c). The
runs started after the 1-minute load average had dropped below 2.5, so the compile that built the binaries was not measured. Each
bifrost-emu binary was built from `git archive` in a temporary directory (the shipped one with `USE_SDL2=1 USE_THUNK_GL=1`, the
headless ones with `USE_SDL2=0 USE_SDL3=0 USE_THUNK_GL=0 USE_MEDIA=0`), so no shared build was replaced.

| Build | Runs (iterations/s) | Median |
|---|---|---|
| tree at `ecbd7dd1`, shipped SDL/GL build | 14,507 / 14,874 / 14,884 | 14,874 |
| same source, headless build | 14,663 / 14,753 / 14,857 | 14,753 |
| 2.0.0-alpha.2 release commit (`556557b0`), headless build | 12,534 / 12,711 / 12,718 | 12,711 |
| QEMU 11.1.1 user mode | 7,992 / 7,981 / 8,065 | 7,992 |

The shipped build is 1.86 times QEMU; the headless build is 1.16 times alpha.2 (alpha.3 measured 1.05 times in the October
session). The `bench_*` table in the README comes from `Scripts/Bench/run_benchmarks.py --mode both --warmups 1 --runs 3` on the
shipped build for `bench_mips` (process wall time: JIT 0.177 s, interpreter 15.79 s, so 800M instructions, 8 per loop
iteration by disassembly, are about 4,515 and 51 MIPS), and three direct runs per mode of each other program for its own timer
(the runner keeps only the last run's output).

Limits: one host and one benchmark. The desktop was in use: a QEMU system VM (about 14% of one core) and an idle Asgard realm
(under 1%) ran throughout, so a few percent is noise even though these runs spread only 1% to 2.5%. The alpha.2 binary scored
3% higher than on October 27 (12,711 against 12,332), so numbers are comparable within a table, not across dates. At 160,000
iterations the shipped build runs 10.8 s, 8% over CoreMark's ten-second minimum; a build above about 16,000 iterations/s needs a
larger count, and the CRC for a new count has to be taken from QEMU again. Not pinned to a core, and no `BIFROST_TIER2=1` run.
The November 7 native reference (37,951 iterations/s) puts this at about 39%. CoreMark does not predict game frame rates.

## FP compares in the host flags, and where last-level misses come from (2026-11-07)

`fcmp` built NZCV with `pushfq`, a chain of up to three data-dependent branches and a read-modify-write of pstate: about 22 host
instructions and 110 bytes on the hot path of every compare, with branches that mispredict on random outcomes. When the compare
feeds a conditional branch or an integer select (`b.mi`, `cinc`), `FP_CMP` now leaves its result in the host flags, as `SUBS`
does: `seta`, `setb` and a `cmovp` pick two small integers and one `cmp` of them leaves exactly the flags a subtraction would for
each outcome (greater 1-0, equal 0-0, less 0-1, unordered 0x80000000-1), and the consumer reads them. Pstate is written only where
the flags are still live, by the existing materialisation. A compare that feeds `fcsel`, `mrs` or anything else keeps the old
sequence: with the lazy flags audiomix (clamps that rarely fire, then `fcsel`) was 17-38% slower, because the old branches were
predicted and took the compare off the data path while the lazy flags put it on a longer one. `FCCMP` is unchanged.
`Tests/Unit/jit_fcmp_flags.c` checks every pair of {-inf, -2.5, -0, +0, 3, +inf, quiet NaN, signalling NaN}, single and double,
register and `#0.0` forms, `FCMP`, `FCMPE` and `FCCMP` (condition true and false), plus branch and `cset` consumers (2328 checks;
it passes under QEMU, with the JIT in each cache configuration, with `--no-jit` and under `BIFROST_JIT_VERIFY`).

Measured here (same method as the sections below, against the build before this change): cull 33.9 to 27.1 times native, collide
11.4 to 8.1, particles 3.4 to 3.0, the other six unchanged; on a frame of all nine kernels, time -7.3%, cycles -6.6%, host
instructions -3.4%, branch mispredicts -12.6%; the cull loop's executed code spans 80 cache lines instead of 84. L1 miss counters
did not move beyond their run-to-run noise (instruction misses varied between 188k and 260k across identical runs).

Where last-level misses come from: a CoreMark run (`Tests/Unit/coremark.elf`) shows about 3.0M last-level misses and 20M L1D
misses at 2,000 iterations and at 20,000 alike, so they are fixed costs of the process, not of executing the guest; L1 instruction
misses do scale, at about 60 per iteration. A trivial guest costs 0.65-0.75M last-level misses and 39.6M instructions (10 ms) in a
warm process, with the dynamic loader relocating 103 libraries (the FFmpeg stack and its codecs are linked in). A sampled
`cache-misses` profile of one CoreMark run put 61% in `ld-linux`, 20% in the emulator (`GraphicThunk::register_function_` 7.5%,
`translate_block` 2.3%), 10.5% in libc and 0.9% in generated code; that was a single, cold run and is only indicative. So a
whole-process miss count against another emulator largely compares startup and translation, which a leaner loader footprint,
lazily registered thunks and less emitted code would cut, not the generated code's behaviour.

## Scalar FP cold steps after the block (2026-11-07)

Every scalar FP operation had its ARM-semantic step (the NaN path: commit, single-step the interpreter, reload the vector cache)
emitted inline right after it, with the hot path jumping over it. That step is a few hundred bytes, so hot code was spread thinly
over many cache lines and every FP operation carried a taken `jmp`. `emit_fp_cold_tail` now defers the step to the end of the
block with the register layout captured at that point, as the vector guards already did, and the hot path falls through.

Measured here (2026-11-07, same method as below): in the nine-kernel set's cull loop the seven hot blocks, which occupy 342 cache
lines and 21 KB, now execute from 84 distinct lines instead of 118 (samples can miss a line, so these are lower bounds). Running all
nine kernels as one frame, L1 instruction misses fell from 260k to 207k and host instructions by 2%; time, cycles and the
per-kernel ratios did not change, because none of these workloads is bound by L1: the cull loop's hot code is about 5 KB. The
counter `ic_fetch_stall.ic_stall_any` rose from 1.36 to 1.66 billion cycles over the same runs and I have not explained it. Total
emitted bytes are unchanged (the steps moved, they did not shrink), so code-cache size is not affected. Whether a larger
workload gains in time is untested: Zenless Zone Zero was not available.

## LD2-LD4 and ST2-ST4 inside the block (2026-11-07)

Multiple-structure NEON loads and stores (`ld4 {v0.4s-v3.4s}`, `st2`, ...) used to be `SIMD_NATIVE_STRUCT`: a C++ helper
(`native_structure`) that ended the block, so every one cost a dispatch and a generic loop. Clang emits them to move array-of-structure
data (float4 positions and quaternions, RGBA pixels, stereo samples) in and out of registers. On a reconstructed engine-shaped
kernel set (below) a quaternion blend spent 74% of its samples in the emulator's own C++ (`native_structure` 39%, `run_block` 20%)
and a 4-bone skinning loop 27% in `native_structure` and 15% in `run_block`, at 96 and 52 host instructions per guest instruction.

`SIMD_STRUCT_MEM` replaces the helper for LD2-LD4 and ST2-ST4 of every element size and both vector widths. The translator emits
it when the register list does not wrap past V31 and the arrangement is valid (not `.1D`); the post-index base update follows as
ordinary IR, so the op writes no GPR. One software guard covers the whole span (`n` x 16 or 8 bytes) and steps the guest
instruction on any failure, so the loads cannot fault and no vector register changes before every byte is read. The emitter
(`CodeGen/FloatSIMD/SIMD/Structure.cpp`) loads the chunks and shuffles in registers: `LD2`/`ST2` are one unpack or `shufps`
(plus a `pshufb` mask for 8- and 16-bit elements), `LD4`/`ST4` a 4x4 transpose of 32-bit lanes after a per-register grouping
mask, 64-bit arrangements two unpacks, and `LD3`/`ST3` plus any other combination a generic `pshufb` gather or scatter (a mask,
a shuffle and an OR per output and chunk, so tens of host instructions; correct, not tuned or measured). The op uses XMM0-2 and XMM12-15 only and tells the vector allocator so
(`vec_inst_effects`, clobber set 0xF007), so a loop's pinned vectors, which fill XMM3 upward, usually stay in registers. Tier-2
stops at the op. The single-lane forms (`ld1 {v.s}[i]`), the replicate forms other than `LD1R {Vt.T}`, `.1D` and wrapping lists
still use the helper.

`Tests/Unit/jit_neon_struct.c` builds every combination as a real instruction word at run time (LD2-LD4 and ST2-ST4, every
element size, both widths, register lists at three positions including V28-V31, no writeback, immediate and register post-index
by X2 and X30, SP as the base) and compares the registers, memory and moved base with a reference model written independently
of the JIT and the helper. The model itself passes under QEMU (1699 checks). It also covers a span ending exactly at a page end
(must succeed) and one byte past it (must fault with the PC at the instruction and the base unmoved), vectors live across the
op in loops, scalar FP around it, twelve live accumulators around an LD4 and an ST4, and a load/store round trip. It passes with
the JIT, with `--no-jit` and under `BIFROST_JIT_VERIFY` (the fault section is skipped there: `verify_jit.sh` passes `no-fault`
and then runs the full fixture in a normal pass). `make verify` passed (103 differential fixtures, 11 threaded oracle runs).

A post-index register offset of X30 had been treated as `#0` in the interpreter, the helper and the translator's plain `LD1`/`ST1`;
only `Rm` = 31 selects the immediate form. QEMU agrees with the fix, and `jit_neon_struct` fails on the old code (130 checks).

Measured here (2026-11-07, Ryzen 7 5800X3D, a game running, one core pinned, minimum of 40 frames, interleaved runs), on
nine kernels I wrote to resemble engine code, one source built by clang 22 for AArch64 and for x86-64-v3 (no AVX-512), checksums
identical to the native build: times native before and after, skinning 45.8 to 11.2, anim 22.7 to 4.2, the other seven within
noise of their old values (particles 3.6, audiomix 6.1, matmul 2.1, cull 34, collide 11.5, hash 5.5, vm 0.87); geometric mean 7.63
to 5.38. This is not the earlier throwaway corpus, so it does not continue the 4.15x figure of 2026-11-03, and it is no
measurement of a game. Split a kernel's ratio into guest instructions over native instructions (the compiler: cull's AArch64
loop is 4.5 times the instructions of the x86 build, which vectorized across planes) and host instructions per guest instruction
(the JIT: 5 to 15 for these kernels, 52 and 96 before this change). The first part is not the JIT's to fix. Skinning is still
14.5 host instructions per guest instruction after the change, and the scalar FP loops pay the block-boundary cost of
[the vector cache](../JIT.md#regions-experimental-off-by-default).

Tried and dropped: writing a cached single-precision result with one `insertps xd, xmm, 0x0E` instead of `pxor`/`movss`/`movaps`.
It was 5% faster on the audio mixer and 14% slower on cull (34.2 to 39.8 times native), with the rest unchanged.

## CoreMark native reference (2026-11-07)

The native reference the 26%-of-native milestone was waiting for, on the same Ryzen 7 5800X3D, with the CPU governor on
`performance` (all 16 threads, boost on; about 4.44 GHz). CoreMark v1.01 (EEMBC's `v1.01` tag) built with `make PORT_DIR=linux64
XCFLAGS="-DPERFORMANCE_RUN=1 -DITERATIONS=160000"` and gcc 16.2.1 at its default `-O2` (no `-march=native`), run as
`coremark.exe 0x0 0x0 0x66 160000 7 1 2000` pinned to one core: 37,951 / 37,951 / 37,933 iterations/s, `crcfinal` 0xa14c. The
JIT (HEAD 36801777, default build, unpinned, `run_benchmarks.py --bench coremark --warmups 1 --runs 3`): median 10.83 s, 14,785
iterations/s, every CRC valid. That is about 39% of native. A first native run on a power-saving governor gave 28,700, 32% low,
so a CoreMark comparison is only meaningful with the governor fixed. The native build is gcc `-O2`; the AArch64 guest was
built with `-O3`, and a tuned native build would score higher. The Ryzen 5 9600X (5.68 GHz overclock) that measured about
24,000 iterations/s on November 4 is at roughly 40% of its own native score. Pinned and `BIFROST_TIER2=1` runs were not made here.

## Growing indirect-branch tables and shared block exits (2026-11-03)

Each thread's IBL table (`FrostJIT::IblTable`) starts at `IBL_MIN_ENTRIES` (1,024) and quadruples up to `IBL_MAX_ENTRIES` (65,536) once it
has replaced one target per entry since its last resize. Only `entries` moves: the header stays put, so a table pointer saved across a
nested run (`IblGuard`, Tier-2 trials) stays valid. The probe reads the mask and entry array from the header. In a Subway Surfers lobby,
65,536 gave 34.1M dispatches a minute, 16,384 gave 42.7M, and the old fixed 4,096 gave 64.6M.

`emit_cold_stubs` adds a shared frame exit (`frame_exit_stub_`), and the probe's miss jumps are `jcc rel8`: every miss lands just past it.
Recording compiles (`use_cold_stubs()` is false) keep the inline tail, so a disk-cache session records slightly larger code.

Code fell from 64.5 to 61.0 bytes per guest instruction in that lobby, with no measurable change in CPU time: three baselines spread from
198 to 238 billion cycles over 60 s, which would hide a small effect. Pinned to one core, 15 runs each and alternating builds, `mips`, `sort`,
`matrix`, `fib` and `jit_dispatch_cache_growth` moved by about 1% or less and `bench_dispatch` was 2.6% slower. Those are small workloads;
other CPUs were not measured.

The probe shrank instead, from 105 to 73 bytes in MT. It took 10.2% of the bytes on instruction-cache lines that missed in Arknights,
in 28% of the hot blocks, and is still one per site. The table stores its mask pre-scaled (`byte_mask`), so one shift replaces two, and a
pointer to the epoch replaces a 10-byte constant. MT probes drop the generation check: every generation change advances the epoch, and a
native entry takes its lease before it syncs the table, so an entry made stale fails the epoch compare. Code without that compare (ST and
timed sampling) keeps the check. On a generated stand-in matching Arknights' counters this was 1.7% faster, `bench_dispatch` about 2%.

**Do not share the probe.** A stub for the lookup, with each block keeping its own `jmp [rcx+entry]`, reached 57.8 bytes per instruction and
passed every test, and the lobby showed nothing, but `bench_dispatch` was 44% slower (0.96 s to 1.39 s). Sharing only the exit cost about
3%, so the probe was the cause. The likely reason, not isolated, is the added `call`/`ret` and branches that lose per-site prediction.

`jit_dispatch_cache_growth` replaces code at an address only a grown table reaches: clearing just the first 1,024 entries on a generation
change makes it fail, which the fixture missed before that check was added.

## Vector FMLA by element, LD1R, loop bodies and Q accesses (2026-11-03)

Four changes from profiling the game-kernel workload (see the next section) against a native AVX2 build:

- **Vector FMLA/FMLS by element** (2S/4S/2D) are `SIMD_FP_FMA` with a Vm element (`SimdFpArithParams::lane`, IR `cond` =
  element + 1), broadcast into scratch XMM2 the way indexed FMUL does, then one FMA3. They used to be the out-of-line
  `IndexedFma` helper, which calls libm `fmaf` per lane (single precision), or the interpreter (FMLS and doubles).
  `fp_decode::vector_fp_fma_by_element` decides for the translator and the fallback predictor; it runs before the native SIMD
  table, so `IndexedFma` is no longer reached for these words. Reserved D forms (Q=0 or L=1) and FP16 are unchanged.
- **LD1R {Vt.T}** (one register, not .1D) is a guarded `LOAD_MEM` of the element and the native `SIMD_DUP`, then the post-index
  update. It was `native_structure`, a C++ call per execution. The base moves after the load, so a fault leaves Vt and Xn as
  they were. LD2R-LD4R and .1D keep the helper.
- **Loop bodies up to twice the block cap.** A loop of 33 to 64 instructions was cut at 32, so every iteration crossed a block
  boundary and reloaded the vector cache. When translation reaches the cap, `selfloop_extent` looks ahead for the first control
  transfer; if it is a branch back to the block start within twice the cap, the block grows to it. The look-ahead reads only
  plainly mapped executable pages (like `exit_flags_dead`) and decides only the size: the words are recorded if translated, and
  a block that does not grow depends on none of them. The known-tail rule that absorbs a compiled loop tail uses the same limit.
  Longer loops (skinning's 83 instructions) still split; a global cap of 64 helped some kernels and 128 hurt skinning.
- **Q-register loads and stores** (`SIMD_LD16`/`SIMD_ST16`, one register) take the scalar guarded path at width 16
  (`compile_guarded_vec16`): the allocator's registers, one window-table compare, a deferred tail, and one MOVUPD into the
  pinned XMM, or XMM0 and `v_lo`/`v_hi`. The old path evicted six GPRs, loaded a 64-bit limit and kept its page checks and
  slow helper inline. A 16-byte access can cross a page in bytes 8-15, so its tail keeps its own page checks: the shared stubs
  are built for widths up to 8. Pairs and Tier-2 keep the old path.

Tests: `jit_simd_fp_indexed` adds FMLA/FMLS by element for every element, high registers, Vd aliasing Vn or Vm and Q=0, with a
product that survives only a single rounding; `jit_ld1r` (new) covers every arrangement, both post-index forms, SP, a cached
loop and a fault at the instruction; `jit_guard_stubs` adds Q loads and stores at each pressure level with the gate open and
closed, and accesses crossing from a readable page into a userfaultfd-missing one (the only case where the software page checks
decide; a crossing into PROT_NONE faults in the host either way). `run_tests.sh` also runs the by-element fixtures with both FP
caches off, since their default run keeps every register cached. Breaking the S or D broadcast, the FMA element, the LD1R
post-index or DUP size, and routing a 16-byte guard to the 8-byte stub each failed a test. Loading only the low half of Vm on
the uncached FMA path passed the default run and fails only the uncached one. Dropping the 16-byte fault-site registration
passed everything: an unregistered host fault happens to recover in these fixtures.

Game kernels, three interleaved runs against the same native build (ms per frame, times native): skinning 0.706 (8.6x, from
2.72 after the scalar by-element change and 8.25 before it), particles 0.260 (5.4x, from 0.401); the other seven moved within
noise. Geometric mean over the nine: 5.76x native before this session's changes, 4.15x now. Not measured on CoreMark or games.

## Scalar FP by element (2026-11-03)

Scalar FMUL, FMULX, FMLA and FMLS by element (`fmul s3, s6, v0.s[1]`, `fmla d1, d2, v31.d[1]`) ran in the
interpreter on every execution, through the vector by-element code with three scratch registers swapped in. clang emits
them for matrix-times-vector code: Subway Surfers' and Arknights' `libunity.so` contain 2,915 and 2,263 of them.

- **Translation.** They become the scalar ops they extend: FMUL and FMULX an `FP_BINOP` multiply, FMLA and FMLS `FMADD` and
  `FMSUB` with Vd as the accumulator. `FpBinopParams::lane` and `FpFusedParams::lane` name Vm's element (IR `cond` = element
  + 1, 0 for the register form; the validator allows it only on these forms). `fp_decode::scalar_fp_by_element` decodes them
  for both the translator and the fallback predictor; FP16 and the unallocated D form with L=1 stay in the interpreter.
- **FMULX** differs from FMUL only for 0 times infinity, which x86 answers with a NaN; that takes the existing cold step, which
  interprets the real instruction and returns ±2. NaN results do the same for all four, as for other scalar FP ops.
- **The element.** `fp_load_lane` moves it into scratch: `pshufd` from a pinned XMM, or a load from `v_lo`/`v_hi`. The full
  vector cache keeps all 128 bits in its XMM; the low-half FP cache pins only `v_lo`, so an element in the upper half is read
  from memory, which that cache keeps current. Vd is written after the element is read, so Vd may alias Vm.

`jit_fp_pw_elem` sweeps all four forms at every element against C references over 12 values each for Vn, the element and Vd
(NaN, infinities, signed zeros, subnormals, 0 times infinity for FMULX), checks that bits above the result are cleared and Vd
aliasing Vm, and runs loops under each cache, where one register is rewritten as a scalar so its upper elements must read as
zero. A wrong shuffle for S or D, a wrong upper-half address, reading the upper half from a low-half-cache XMM and an FMLA that
ignores the element each failed it. It also passes with `BIFROST_NO_FMA3`, `BIFROST_NO_AVX2`, either cache disabled and Tier-2,
but was not run under QEMU, which is not installed here; its references are C and the interpreter.

A throwaway game-kernel workload (nine engine-shaped kernels, one source built by clang 23 at `-O2` for AArch64 and for
x86-64-v3, the native build kept off AVX-512) put 4-bone skinning at 8.25 ms per frame against 0.082 natively with AVX2. It now takes
2.72 ms (3.0x faster, five interleaved runs); the other eight kernels moved within noise. At that point two thirds of skinning's
time was vector FMLA by element (`IndexedFma`, out of line through libm `fmaf` per lane) and a tenth `ld1r` through
`native_structure`; [the section above](#vector-fmla-by-element-ld1r-loop-bodies-and-q-accesses-2026-11-03) made both native.
CPU skinning is uncommon in current engines; the same instructions appear in transform, animation and physics code, whose share
of game frames has not been measured.

## Exit spills, CSET and two-flag branches (2026-11-03)

A review of the code emitted for the hottest blocks of a throwaway guest workload (tree insert, musl `qsort`,
`snprintf` hashing, a dot product, a switch-dispatched bytecode VM) found waste around exits, flags and constants:

- **Exits store no scratch values.** `BR` (`ret`/`br`/`blr`) and `BRCOND_FALLTHRU` end a Tier-1 block, so they use
  `flush_all_vregs_exit` like the shared epilogue; every indirect exit had stored its target to a frame slot nothing read.
  Regions never admit `BR` and lay out their own direct edges. A memory fault exit drops its scratch stores too: every path
  through it ends the frame, and its loop over mapped architectural registers already covers the dirty ones.
- **Two-flag conditions test `pstate`.** A `BRCOND` whose flags are only in `cpu.pstate` tested one-flag conditions in memory but
  rebuilt RFLAGS (14 instructions, three registers) for the others, so the second branch of `cmp; b.eq; b.hi` paid that for one
  `ja`. HI/LS now compare `pstate & (Z|C)` with C, GE/LT take the sign of `pstate ^ (pstate << 3)`, and GT/LE OR in Z shifted to
  bit 31 (RAX, plus RCX for GT/LE). This relies on bit 29 holding ARM C whatever set it, as the CS/CC test already did.
- **CSET is `setcc` + `movzx`.** CSINC/CSINV become constants plus `CSEL`, so `cset w1, gt` was two constant moves, a copy, a
  `cmov` and a ZEXT. A `CSEL` whose operands are XZR or block constants 0 and 1 now emits `setcc` and `movzx`, and fold-lookahead
  kind 3 skips the constants' moves; the pre-scan accepts only that shape, and 0 and 1 are never wide guest PCs, so every such
  constant is in `jit_consts_`. A `CSEL` read only by a ZEXT 32 joins W-form fusion: its `cmov` is 32-bit, which clears bits 63:32
  whether or not it moves.
- **Flag saves and constants.** `clobber_flags` saves RAX around the pack only when RAX is still mapped (RDX-only callers) or holds
  the next PC; the full form keeps the save, since its callers may stage RAX outside the allocator. ADD/SUB/AND/OR/XOR/MUL use the
  RDX-only form, as every register they use comes from the allocator. `emit_mov_const` picks the shortest constant load, a
  sign-extended imm32 for small negatives instead of a 10-byte `movabs`, for both `IMM` and rematerialization.

On that workload Tier-1 code went from 109,331 to 102,112 bytes over the same 376 blocks (-6.6%), and a 600-round run took 6.88 to
6.98 s against 7.09 to 7.24 s for the previous commit (five interleaved runs each, headless builds from `git archive`, one desktop).
That is one program; CoreMark and games were not measured. `jit_csel` checks CSET, CSETM, CINC and a W-form `CSEL` with dirty
upper source bits for every condition, with flags from MSR, CMP and CMN; `jit_imm_flags_zext` checks constants on each side of the
encoding boundaries outside its QEMU hash; `jit_branch_flags` already drove every condition from `pstate`. Breaking each fix on
purpose (setcc polarity, the HI/LS `cmc`, the 32-bit `cmov`, the HI mask, GT without Z, a positive constant taken as
sign-extended) failed one of them. That last one passed both whole suites at first and was caught only by `BIFROST_JIT_VERIFY`: a
wrong `0x0101010101010101` in musl's string routines rarely changes a result.

Not changed: deferring architectural stores within a Tier-1 block, laying out a conditional exit so its fall-through needs no
jump, and CSEL/`BRCOND_SKIP` flag loads from `pstate`, which still rebuild RFLAGS.

## Shared cold stubs and smaller encodings (2026-11-02)

A Tier-1 guarded access used to carry its own software page checks (58 bytes) and fault exit (45 to 50 bytes) after
the block, which never run in normal execution. Each JIT now emits one copy before its first block
(`FrostJIT::emit_cold_stubs`), and a tail is a `call`, a `je` back to the access and the state commit its own exit needs.

- **Page-check stubs.** One per allocatable address register, width and direction, built by the same
  `emit_guard_page_checks` the inline form uses. A stub preserves every register and sets ZF when the access may
  proceed. The bound and flag rules are unchanged: only the location of the code moved.
- **Fault exit.** The tail loads the guest PC into RAX and jumps to one stub that stores it, calls `jit_fault_step` and
  ends the frame. Vector and pinned-register commits stay in each tail, since they depend on its state.
- **When the full form stays.** A persistent-cache recording keeps full tails, because a call
  out of the block means nothing in another process, so a session with `--jit-disk-cache` does not get the smaller code
  in what it records. `BIFROST_FAULT_TRACE` also keeps them, because its exits pass their block's PC.
- **The cost.** While the gate is closed (a registered, missing userfaultfd page, during an ART compaction), a guarded
  access pays a call and two saved registers: a loop of four accesses went from 2.5 to 4.3 ns per iteration. How long
  the gate is closed in a game has not been measured; Battle Cats and Subway Surfers showed 13 and 11 activations in a
  60 s launch. With the gate open the hot path is unchanged.

Smaller changes in the same pass:

- BRCOND's flag commit no longer saves RAX around the pack: RAX is already flushed there, and its exits load the next PC
  into it right after (`emit_materialize_flags`, `keep_rax`). Other callers keep the save.
- CSEL no longer stores a scratch result to its stack slot on every execution; it stays dirty in its register and
  is spilled if evicted, like other ALU results. An architectural destination still commits eagerly.
- `emit_rex_if_needed` omits a bare `0x40` where no byte register is involved. Byte-register forms must keep it, since
  it selects SIL/DIL rather than DH/BH. `emit_modrm_sib_win` omits a zero displacement: only SIB base 101 (RBP/R13)
  needs one, and the window base is R10.

Measured on one machine against the previous commit, with a throwaway mixed guest workload (hash table, tree, strings,
indirect calls, `qsort`, bytecode VM): emitted code 804 to 521 KB single-threaded (-35%) and 564 to 380 KB multithreaded
(-33%), Tier-1 compile time unchanged, and the VM kernel about 5% faster multithreaded. The other kernels moved less than
the noise of three runs, and the hash-table kernel varied too much to compare. Battle Cats launches measured 103.5 bytes
per guest instruction before and 70.6 after, and Subway Surfers 68.9 after, in runs of different lengths with no input,
so these are indicative only and no frame rate was measured.

`jit_guard_stubs` drives every width and direction, in and across pages, at eight levels of register pressure, with the
gate open and closed, and checks results, fault kinds and handler state; it passes on the JIT, the previous commit and the
interpreter, but has not been run under QEMU. Breaking the stubs on purpose showed what it covers: it caught a missing
userfaultfd check, an inverted answer, swapped pops, a wrong fault PC, a lost RAX and a lost CSEL value. It did not catch two:
swapped read and write checks, which host page protection then reports identically, and a missing ZF clear on the failing
path, which matters only at the exact window bound a guest cannot observe. The address registers reached were RAX, RCX,
RDX, R8, R9, R11 and R13, not R12, R14 or R15.

Found along the way, not changed: with `BIFROST_NO_CHAIN_SKIP=1`, `jit_disk_cache`, `test_posix_timers` and `test_exec_mt`
fail on this commit and the previous one alike. A page registered with userfaultfd without first being discarded after a
descriptor exists is not treated as missing, so a first touch does not fault; the kernel would deliver it.

## CoreMark checkpoint (2026-10-27)

Superseded by the [2026-11-08 re-measurement](#coremark-re-measurement-2026-11-08); kept as the record of the alpha.3 numbers.

`Tests/Unit/coremark.elf` (GCC 15.2.0, `-O2 -static -O3`, an ignored guest fixture) run as
`coremark.elf 0 0 0 160000` on a Ryzen 7 5800X3D desktop. Each binary had one warmup and three measured
runs, interleaved. Every run printed the expected CRCs (`crclist` 0xe714, `crcmatrix` 0x1fd7, `crcstate`
0x8e3a, `crcfinal` 0xa14c) and no "Must execute for at least 10 secs" error.

The runner's old fixed count of 110,000 iterations took 8.4 s on the current build, which CoreMark reports as
an invalid run, so the count is now 160,000 (about 12 s on bifrost-emu, 20 s on QEMU). `crcfinal` depends on
the count; 0xa14c at 160,000 was taken from QEMU 11.1.1 and bifrost-emu matches it.

| Build | Runs (iterations/s) | Median |
|---|---|---|
| bifrost-emu 2.0.0-alpha.3, shipped SDL/GL build | 13,146 / 13,156 / 13,209 | 13,156 |
| same source (HEAD 02475878), headless build | 12,981 / 13,180 / 12,767 | 12,981 |
| 2.0.0-alpha.2 release commit (556557b0), headless build | 12,364 / 12,332 / 12,187 | 12,332 |
| QEMU 11.1.1 user mode | 7,182 / 7,817 / 7,710 | 7,710 |

The two headless builds came from `git archive` of the commit, built with `USE_SDL2=0 USE_SDL3=0
USE_THUNK_GL=0 USE_MEDIA=0` in a temporary directory, so the alpha.2 to alpha.3 comparison (+5.3%, 12,332 to
12,981) changes only the source. The shipped build differs from the headless one in host-library support,
not in the JIT. Limits: one host, one benchmark, a desktop that was not isolated (the first runs followed a
compile, and QEMU's own runs spread 9%), so a few percent is noise. The earlier October 14 figure (9,893.87
at 110,000 iterations) was not remeasured on its binary, and this comparison does not attribute the change
since then to particular commits. CoreMark does not predict game frame rates.

## Software page checks only while a page needs them (2026-10-26)

ART calls `userfaultfd()` when libart loads (`KernelSupportsUffd` in `gUseUserfaultfd`'s static initializer,
[mark_compact.cc](https://android.googlesource.com/platform/art/+/refs/heads/main/runtime/gc/collector/mark_compact.cc)),
and every Umamusume process logs `Using CollectorTypeCMC GC`. That call used to set the software-check flag for
good, so every guest load and store in an ART app took the out-of-line page check (two taken jumps, a 10-byte
`movabs` and about a dozen instructions). A throwaway loop of four accesses per iteration ran 1.8 times slower
with the flag set (2.7 against 4.8 ns per iteration, three runs each).

The flag is now raised only while a page needs it (`Memory::software_check_page`): userfaultfd registered and
missing, the only state whose host page admits a native access the guest must not make. Every page-flag change
goes through `Memory::set_page_flags_locked`, which counts those pages, raises the flag before the first one
changes and clears it after the last one. ART registers its moving and linear-alloc spaces only during a
compaction (`KernelPreparation` to the end of `CompactionPhase`), so the flag is clear between collections.
Generated code is unchanged.

- **Execute-only pages are readable.** Linux arm64's `protection_map` (`arch/arm64/mm/mmap.c`, v6.12) maps
  `VM_EXEC` as `PAGE_READONLY_EXEC` and switches to `PAGE_EXECONLY` only with Enhanced PAN (ARMv8.7); the
  emulated CPU is a Cortex-A72 without it. `Memory::effective_page_prot` applies that rule, as it already did
  for write-only pages; the VMA and `/proc/self/maps` keep `--x`. Umamusume's protector library makes 72 pages of
  its text execute-only in every process, which had kept the flag set for good.
- **MISSING bits are refreshed at registration.** While the flag is clear, native code populates a discarded,
  unregistered page without clearing its MISSING bit. `UFFDIO_REGISTER` therefore clears MISSING on pages that
  `/proc/self/pagemap` shows present or swapped *and* that hold nonzero bytes. The contents test is required:
  a host transparent huge page populates up to 511 untouched neighbours, and trusting pagemap alone cleared
  442 such zero pages of ART's heap in one Umamusume launch, which then read zeros instead of faulting and crashed
  the game after its first collection. Limitation: a discarded page that the guest touches but leaves all zero,
  then registers without discarding again, still delivers a missing fault (Linux would not). ART discards or
  moves every range after registering it. If pagemap cannot be read, the flag stays set as before.
- `check_access` clears an unregistered page's MISSING bit with a compare-and-swap that faults instead when a
  registration lands meanwhile, so the count cannot drift.
- `[mem] software page checks: pages=N activations=N sticky=0|1` (with the `[JIT]` statistics) shows the state.

Measured (one machine): the loop above runs at 2.75 ns per iteration with and without a prior `userfaultfd()`
call. Umamusume EN (unattended, 150 s and 240 s to the title): no crash; the game process reported `pages=0` at
every 30 s sample after 14 activations (one per collection). No in-game frame rate was measured. Tests:
`test_userfaultfd` (a page rewritten by JIT-hot code while nothing is registered stays present after
registering; the host kernel agrees), `test_mem_guard` (a JIT-hot load from an execute-only page agrees with
the kernel's `write()` of it).

## Persistent translation cache (2026-10-26, experimental, off by default)

`--jit-disk-cache` (`BIFROST_JIT_DISK_CACHE=1`, `[jit] disk_cache = true`) stores Tier-1 translations of
file-backed guest code so a later launch installs them instead of compiling. `--jit-disk-cache=verify`
compiles every block anyway and compares the fresh record with the stored one (`verify_mismatches` in the
statistics). `Runtime/CacheRecording.cpp` records and installs; `Runtime/PersistentCache.*` stores.

- **Key.** A record is found by the file the code came from (`Memory::code_origin`: a hash of the path the
  mapping's descriptor names, plus the offset; memfd and deleted files have none) and by MT or ST mode.
  Installing checks the guest words now at the address and the dead-NZCV successor words
  (`flag_dep_table_`) before relocating the code, then publishes through `publish_translation` like a
  fresh compile (granules, back references, chaining, pending calls).
- **Proof compile.** A recording compile logs every `emit_u64` field; emitters that embed a host address
  declare it with `note_host_reloc` (image, JIT object, window base, page flags, MT edge cell), and every
  constant from 0x10000 to 0xFFFF_FFFF takes its imm64 form (`wide_guest_pc`): it could be a guest PC of a
  block mapped below 4 GiB, and the choice depends on the value alone, so the same code records the same bytes
  at any load address (an earlier rule keyed on the distance to the block made verify report thousands of
  encoding-only mismatches across Umamusume's processes). Before publication the block
  is compiled again at guest PCs shifted by `kOracleBias` (`record_oracle_`; fetches subtract the bias,
  everything it appended is discarded). Outside the logged fields the bytes must match; each field must be a
  constant, a declared address that lies inside what it names, a guest PC (moved by the bias) or a code
  address (moved by the copy's distance). Edges, fault sites, words and dependencies must agree up to the
  bias. A constant equal in both compiles that lies in host memory (`host_address`, or a page `mincore`
  reports mapped outside the guest window) is an undeclared address and leaves the block unrecorded.
  Anything unexplained costs a cache entry, never a wrong translation.
- **Off when** Tier-2, `BIFROST_JIT_VERIFY`, leaf inlining, `BIFROST_MALLOC_INTERP` or block tracing is on.
  Blocks with direct BL call sites, inlined leaves or interpreter-only bodies are not recorded.
- **Fingerprint.** One directory per application (`BIFROST_JIT_CACHE_APP`, set to the package by the
  managed launcher; else the program name and a hash of its path) and per codegen fingerprint: the emulator's
  GNU build-id, CPU features, window size, code-buffer size, chain/direct-call/W^X/FMA3/AVX2 state and the
  value of every `BIFROST_*` switch the JIT and `DebugFlags.hpp` read. The build lists those switches from
  the sources into `$(BUILD_DIR)/generated/JitCodegenSwitches.inc` (the Makefile's `JIT_SWITCHES` rule), so
  a new switch cannot be left out.
- **Memory.** A process keeps `main.bin` mapped only to search its index in place; the record a lookup finds, in
  `main.bin` or a segment, is read with `pread` into a buffer of the calling thread (valid until its next `find`), and
  segments are unmapped once indexed. Mapped records stayed resident: every read faults in 64 KiB around it
  (fault-around, which `MADV_RANDOM` does not stop), and the session Zygote's mappings went to each forked helper, so a
  Battle Cats session with the cache on held about 1.7 GB more PSS than with it off (2026-11-11; 0 MiB of cache files
  resident afterwards). `--verbose` prints `[JIT] disk cache files: mapped=… resident=…`, the index's Rss.
- **Storage.** `$BIFROST_JIT_DISK_CACHE_DIR`, else `$XDG_CACHE_HOME/bifrost/jit`, else `~/.cache/bifrost/jit`.
  Each process appends checksummed records to its own `seg-<pid>-<n>.bin`, locked (`flock`) before its
  header is written; a header-less segment is treated as abandoned only after a minute. Once segments reach
  4 MiB or an eighth of `main.bin`, the next long-running process merges unlocked segments into a new
  `main.bin` (sorted index read in place, `rename` over the old one) in the background, keeping the most
  recently used records within three quarters of the budget (`BIFROST_JIT_DISK_CACHE_MB`, or `_KB` for tests, default 512 per
  application). Opening the cache first removes other fingerprints' directories (older builds) down to
  three quarters of the budget, so a new build does not drop what it records. The cache stays off when a
  directory on the way is not the user's own or is group/world-writable, or when the filesystem has no
  `flock`.

Measurements (one machine, 2026-10-26; the root binary of that day): 18 dynamic glibc/musl, threaded and
dlopen guest programs reused 98.9–100 % of their blocks with output identical to cache-off runs, and verify
mode found no mismatch. `qt_test` (7,900 blocks): about 185 ms cache off, 105 ms reusing, 287 ms recording
(the proof compile doubles compile time on the first launch and after every rebuild). `bench_sort`,
`bench_matrix` and `bench_fib` ran at the same speed from cached code. With a build whose call sites did not
declare their helper addresses, `mincore` rejected every affected block (4,784 of 7,894 in `qt_test`) and the
reuse run stayed correct.

Umamusume (EN 1.35.2, managed Asgard session, unattended 150 s runs, 2026-10-26): the game process records
about 400,000 blocks in its first launch and fills the 512 MiB budget (about 1.3 KB a record; later blocks are
dropped). A second launch in verify mode found 517,000 stored records equal to fresh compiles in the game process
and 141,000 to 190,000 in each helper process, with no mismatch. Starting from the cache, 200,000 to 390,000
blocks per launch were installed instead of compiled, and the game reached its first Unity log 10.4 to 12.7 s
after start (three launches; 12.2 s in the one launch without the cache, 15.2 to 15.7 s while recording), too
few runs to state a startup gain; the recording launch reached its later
milestones about 25 % later than a launch without the cache. Unattended runs stop at the title, which needs a
tap, so play past it from the cache has not been checked.

Not yet validated: play past Umamusume's title and other Android games from the cache (ART JIT code is
memfd-backed and never cached; native libraries are), a game session that renews its code cache, and network
filesystems. Host addresses embedded as 32-bit immediates or
RIP-relative operands outside the block are not covered by the checks above: emit host addresses as imm64
with `note_host_reloc`. Tests: `Scripts/Testing/test_jit_disk_cache.sh` (`run_tests.sh` entry
`jit_disk_cache`).

## Code-cache generations and syscall exits (2026-10-25)

Generated code is never recycled in place: a stale function pointer, a chain edge or a live native
frame can still point into it. A full code cache therefore used to leave the process in the
interpreter for good, and a long session only ever grew. Melon Playground reached 968 MB of
code mapping after ten minutes (4.7 to 5.0 GB resident for the game process).

A full cache is now replaced as a whole. When a compile runs the budget out
(`BIFROST_JIT_CACHE_MB`, default now 512 MiB), `translate_entry` asks the emulator for a successor
(`Emulator::renew_jit`): a fresh `FrostJIT` becomes current and the full one is retired
(`FrostJIT::retire`: `invalidate_all`, then the retired flag, then the global epoch advances).
`Emulator` keeps every instance in a `JitSet`; the last is current. Only the shared instance is
renewable (per-thread instances, `BIFROST_NO_SHARED_JIT=1`, keep the old behaviour).

A retired instance stays mapped until no thread can run its code (`Runtime/Generations.{hpp,cpp}`).
Every thread has a slot. At a dispatch boundary with no generated frames (`cpu.jit_call_depth == 0`
at `run_block` entry) it reads the epoch and stores it (acked); a retired instance's `run_block`
forwards to the current one, so an acked thread runs only newer code. A thread blocked in a
syscall that a block handed back to C++ is parked (below); leaving the park exchanges the flag
with a full barrier before the epoch read, which orders a reaper that saw "parked" before the
thread's forward. A reaper thread releases an instance once every slot is acked or parked
(`FrostJIT::release_resources`): it unmaps the code buffer and the fault table and frees the
per-block metadata, including the heap cells the generated code addressed directly (MT edges,
hot counters, Tier-2 monitors). The 56 KiB object stays, because generated code embeds the
address of members such as `cache_generation_` and a parked thread may still return through
`run_block` on it. It then calls `malloc_trim`.

Syscalls leave generated code first. A block that reaches a non-thunk SVC stores its address in
`cpu.jit_svc_pc` and returns; `run_block` (and the nested `jit_call_helper` loop) runs the syscall
from C++ (`FrostJIT::run_pending_svc`) with `cpu.pc` already advanced, as before. A thread blocked
in futex, epoll or sleep then has no generated frame on its stack, so it does not hold the retired
cache. Thunk SVCs (`x8 == 0x1000`, GL/audio/display calls: short and very frequent) stay inline. A
signal or the debugger that moves `cpu.pc` first drops the pending SVC, and the guest re-executes
it where it resumes, which is the architectural behaviour for a signal that arrives before the
instruction. `run_pending_svc` clears the field before the syscall, because `clone` copies the CPU.

What can keep a retired generation alive: a thread blocked inside generated frames (a thunk SVC,
a native nested call from `jit_call_helper`), or one that never returns to its dispatcher. At most
one retired instance may be unreleased (`kMaxUnreleased`); while it is pinned the current one, once
full, falls back to the interpreter exactly as the single cache did before. So the worst case is
twice the budget, which with the 512 MiB default equals the old 1 GiB ceiling. A nested
`jit_call_helper` loop follows the current instance once its own is retired (`retarget_scope`), so
a long callee does not interpret forever; helpers called from generated code (Tier-2 fire,
trials, feedback) use `FrostJIT::running`, the instance whose code is executing. Under
`BIFROST_NO_CHAIN_SKIP=1` (ordinary frames, native BL/BLR calls) the whole program runs inside
nested frames, so only the first generation is ever replaced and later ones fall back.

`[JIT] generations: retired=N released=M blocked_by_threads=K` (with the other `[JIT]` lines under
`BIFROST_STATS_PERIOD` and at exit with `--verbose`) shows whether releases keep up and how many
threads kept the oldest retired instance alive at the reaper's last look.

Measured (2026-10-25, one host; the recompile cost is the price of the bound):

- `bigcode` (a throwaway guest, not in the repository: 60,000 distinct functions called round-robin,
  three passes; one pass translates 240,296 blocks, 680 MB of code; peak host RSS from `/proc/PID/status` VmHWM). The
  results are identical at every budget.

  | build, budget | peak RSS | wall time |
  |---|---|---|
  | before, 1024 MiB | 949 MB | 7.1 s |
  | after, 1024 MiB | 949 MB | 7.2 s |
  | after, 128 MiB | not sampled | 20.7 s |
  | after, 64 MiB | 179 MB | 20.8 s |
  | after, 32 MiB | 138 MB | not timed |

  When the code in use exceeds the budget every pass recompiles it (this workload is the worst case,
  a cycle larger than the cache), so the wall time is the compile time of one pass per pass. When it
  fits, nothing changes.
- A syscall loop (`getppid`, 1.5 M calls, pinned to one core, five alternating runs): 106 to 118.5 ns
  per call (+12 ns: the extra dispatch). An indirect-call loop (20 M calls through a table of eight):
  5.0 ns per call before and after.
- Melon Playground, five minutes of play with the 512 MiB default, one run: game RSS 3.87 GB with a 398 MB
  code mapping at 266 s, flat at 3.85 to 3.89 GB from about 110 s to 295 s. The JIT was replaced twice and
  both old generations were released (`retired=2 released=2 blocked_by_threads=0`: no thread pinned a
  generation); the current one held 582,164 blocks and 423 MB of code, metadata 289 MiB. The pre-change
  reading from another session was 4.70 GB with an 858 MB mapping at 263 s and 5.03 GB at 633 s. This is
  not a controlled A/B (different play, one run each; the side-by-side run with the old build was stopped),
  and whether the two renewals caused a visible hitch was not recorded. A renewal discards every block, so
  each one recompiles the working set (hundreds of thousands of blocks, seconds of compile time across the
  threads that need them). The persistent translation cache (`--jit-disk-cache`, see
  [its section](#persistent-translation-cache-2026-10-26-experimental-off-by-default)) is meant to make
  that cheaper; it was run together with renewals only on the pressure fixture (correct results), not in a game.

Tests: `Tests/Unit/jit_cache_generations.c` through `Scripts/Testing/test_jit_generations.sh` (1 MiB
budget, about 500 renewals: sleepers in nanosleep and futex, a futex wait inside a nested call,
nested call loops that compile throughout, rewritten code, signals, a fork afterwards; every result
checked), and `test_jit_cache.sh`, which now expects renewals at a 1 MiB budget.

## MT preemption epoch, forward edges and cell calls (2026-10-23)

MT code paid for bounded execution with a shared read-modify-write: every chain edge, IBL probe and
self-loop back-edge ran `sub dword [cpu+jit_chain_budget],1`, a loop-carried store-forwarding dependency, then
loaded and tested its target cell. Measured on a clean `e7ed1b3c` build, a second (idle) vCPU made a 60M-iteration
LCG loop 21% slower, recursive `fib(18)` 22%, a byte copy 53% and `malloc`/`free` 58%, with the same code
generator in both modes, so the tax was MT's own.

- **Epoch poll.** `g_jit_preempt_epoch` (`Runtime/Preemption.hpp`) is advanced by a detached ticker thread every
  1 ms once `enter_multithreaded()` runs, and by every `invalidate_dispatch_cache()`. Each dispatcher entry
  (`run_block`, `jit_call_helper`, Tier-2 trials) calls `jit_grant_lease(cpu)`, which records the epoch in
  `CPU::jit_epoch_seen` before native code starts. MT back-edges and IBL probes only load both values
  (`emit_preempt_poll`: 2 loads and a `jne`, no store); a mismatch takes the existing cold exit to the dispatcher.
  A bumped epoch also revokes in-flight loops of retired code, as the cell clear did. The thread loops, the SDL
  thread loop and the main loop drain host and cross-thread signals on every tick, since native loops now return
  once per tick rather than every few thousand edges. The edge budget stays for ST code and for timed Tier-2
  sampling code, whose trial windows count dispatcher resumptions (`preempt_by_epoch()`).
- **Forward edges.** A static edge to a higher block start cannot close a cycle, so it emits only the cell jump
  (`mov r11, cell; jmp [r11]`). Only edges with `target_pc <= current_start_pc_` carry the sentinel compare and the
  poll. An empty cell now holds its own cold-exit address (`MtCell::cold`), so no emptiness test is needed.
- **Self-loops.** The MT back-edge is an immutable direct `jmp` to the body behind the poll and the sentinel
  compare (`cmp qword [cpu+stop], imm32` for pcs below 2 GiB) instead of a cell load and `jmp rax`. When the block
  does not read flags across iterations, the NZCV store is skipped as in ST: MT's epoch and sentinel exits resume at the
  same head, which rewrites the flags first. This also leaves a loop head that faults with stale NZCV, exactly as the ST
  loop already does.
- **BL.** MT `BL` is `call [cell]` with the same setup as the ST direct call. The cell holds the callee's entry, or
  this call site's `jit_call_helper` slow path while the callee is untranslated or retired, so invalidation cannot
  leave a stale callee address. The callee-completion guard after the call is shared with ST.

Edge cases kept: the epoch is read before native code starts, so a tick during entry is seen at the next poll; a
fork child keeps the JIT and restarts the ticker when the JIT is MT (see "A fork child keeps the JIT" above; it runs
interpreted only when the JIT's locks could not be taken), an exec'd image gets a fresh JIT
(`Emulator::restart_jit_for_exec`, because `jit_wanted_` remembers that one was enabled),
and the ticker is forgotten in a fork child (`pthread_atfork`) so an exec'd multi-threaded program starts its own;
`BIFROST_NO_CHAIN` and `BIFROST_NO_DIRECT_CALL` keep their meanings. Not changed: code blocks that never reach a backward edge, IBL probe or cell call (long straight-line
chains) are bounded by their length, as before for ST.

Measured on the 5800X3D, median of five, ns per iteration, ST vs MT with an idle second vCPU (MT tax):
`loop` 1.04 vs 1.14 (+9.6%, was +21%), `branchy` 18.50 vs 18.17 (-1.8%, was +9%), `chase` +6.6% (was +13%),
`calls` 32.6 µs vs 34.2 µs (+5.1%, was +22%), `copy` 0.97 vs 1.11 (+14%, was +53%), `tiny` 0.69 vs 0.93 (+35%,
was +46%), `mutex` +5.8% (was +17%), `atomic` -5.6% (was +23%), `malloc` +22% (was +58%); ST is unchanged. The
remaining tax on `tiny` is a two-instruction loop body next to the poll, sentinel compare and jump: it is front-end
bound and was not reduced further by dropping an instruction.

## Self-loop back-edge writeback (2026-10-12)

The back-edge jumps to the body start, whose allocator state holds only the
loop-carried pins. Any other dirty architectural register cached in a host
register was previously written back only on the exits emitted after the
self-loop slot, so the next iteration's `LOAD_REG` read the previous value.
`emit_selfloop_backedge` now stores every dirty, unpinned architectural vreg
(`store_dirty_unpinned_arch_regs`) before the slot in both ST and MT forms;
pins stay in their registers and the exits keep their own writeback.

Android 15 Bionic's `__strrchr_aarch64` exposed it: its scan loop writes x11
with `UMOV` (a direct architectural write, never pinned) and reads it in the
next iteration's `csel x7, x11, x7, ne`. Whether x11 stayed dirty in a host
register depended on allocation, so the result depended on which path compiled
the loop first. After unaligned scans, an aligned 104-byte path returned
index 73 instead of 94. Unity's il2cpp first-launch extraction built
destinations such as `il2cpp/ets/bin/.../ystem.Drawing...`, failed, and showed
"Not enough storage space to install required resources." in SpongeBob 5.12.0.

## Bounded MT self-loops (2026-10-11)

Tier-1 conditional branches to their own block now retain the current frame,
eligible GPR pins and cached vectors in MT mode. The back-edge uses an immutable
guard and an atomic cell pointing to this translation's body, bypassing prologue
reloads. It checks the callback stop PC and the preemption epoch (it used a
256-edge lease until 2026-10-23); expiry or revocation commits carried state and returns to dispatch.
Range/full invalidation clears the cell. Target refresh and Tier-2 publication
never redirect a body cell into a different translation's frame or register
layout. Cells and retired code retain the existing lifetime policy.

BRCOND commits NZCV before the MT guard because its checks overwrite host
flags and any iteration may become an exit, unless the loop head overwrites
all four flags first (see "Dead NZCV stores at block exits"). The ST-only
loop-carry shortcut remains ST-only. CBZ/CBNZ and TBZ/TBNZ preserve their pre-branch NZCV contract.
`BIFROST_NO_SELFLOOP=1` restores ordinary loop edges; `BIFROST_NO_PIN=1`
disables GPR pinning, and `BIFROST_NO_CHAIN=1` also disables MT body edges.
Both frame layouts support this path. Tier-2 multi-block regions retain their
whole-iteration entry policy described below.

In one matched synthetic batch, 200 million counter-loop iterations used
239.2 → 195.2 ms of thread CPU time (18% less), and a two-lane vector
accumulation loop used 1535.5 → 241.0 ms (6.4x throughput). The flag-heavy
integer loop was unchanged at approximately 286 ms. These are local loop
measurements, not game FPS or general MT scaling guarantees. See
[validation and measurement bounds](../../../../Docs/archive/TESTS-history.md#bounded-mt-self-loops-2026-10-11).

## Chain-skip exits no longer load RDI/RSI (2026-10-26)

Every Tier-1 exit loaded `mov rdi, rbx; mov rsi, [rbx+jit_emu]` (10 bytes) for its chain target. Under chain-skip
no target reads them: blocks, cache-installed blocks and regions enter past their prologue's `mov rbx, rdi` and
emulator store, and so do IBL hits. The readers were the code between the exit and its target, which now
addresses the CPU through RBX like everything else: the MT chain slot (`jit_stop_pc`, the preemption poll, the ST
budget) and the indirect-branch probe. The Tier-2 trial chain wrapper also switched to RBX; its cold tail sets
RDI/RSI itself before it jumps to the full region entry, and its quota tail reads the PC through RBX before the
pops restore the caller's RBX. Exits still load both in the ordinary frame layout (`BIFROST_NO_CHAIN_SKIP=1`),
whose slots jump to `fn`, and Tier-2 region exits keep theirs (cold-entry edges target `fn`). Those two pop first,
so their MT slots read the CPU through RDI; reading RBX there took whatever the C++ caller left in it, and
`jit_tier2_discovery` only crashed when the compiler left it null (GCC 13 and 14, a hang with clang 18, a pass
with GCC 16).

`qt_test`: 98.6 to 95.2 bytes per guest instruction. `bench_dispatch` ran in 1.90 s against 2.31 s (seven
alternating runs), but it varied between 1.95 and 2.30 s across today's builds with layout alone, so the size of
that gain is uncertain; `bench_fib` and `bench_sort` within about 2%.

## Smaller fault exits and one frame return per block (2026-10-26)

Every guarded access also carries a recoverable fault exit, and every Tier-1 exit its own 13-byte frame return
(`mov rsp,rbp; pop x6; ret`). Three changes:

- `jit_fault_step` returns `cpu->pc`, so the exit no longer reloads it (7 bytes), and reads `block_pc` only under
  `BIFROST_FAULT_TRACE`, so the 10-byte start-PC immediate is emitted only then.
- The fault exit aligns its call with `push rax` instead of `pushf`/`popf`: NZCV was committed before the access
  (`clobber_flags` in `compile_guarded_mem`), and the frame return's `mov rsp,rbp` drops the push. POPF is 37
  macro-ops on Zen 3 (Agner Fog's instruction tables) and runs on every interpreter-stepped access.
- A fault exit jumps to a frame return already emitted in its compile unit (`emit_frame_return(true)`,
  `frame_return_off_`, reset with the block or region and by `rewind_codegen`; `jmp rel8` when it reaches). The
  jump stays inside the block, so cached blocks stay relocatable. Block exits keep their own: they return to the
  dispatcher whenever their chain slot is unpatched, and sharing theirs too made `bench_dispatch` 10% slower
  (2.30 to 2.56 s, seven alternating runs) for 1.4 bytes per instruction more.

`qt_test`: 110.2 to 98.6 bytes per guest instruction; Umamusume's game process 120.7 to 107.0 (that run shared
block exits' returns as well, so the shipped figure is slightly higher). `bench_dispatch`, `bench_fib`,
`bench_sort` and `qt_test` within 1%.

## One compact checked path per guarded access (2026-10-26)

Each Tier-1 guarded scalar access carried about 122 bytes of checked path after the block, run only while
software checks are on: the real bound, then two copies of the page check, each with a 10-byte `movabs` of the
page-flag table, an `add`, a `movzx`, and 64-bit `and`/`cmp` with imm32. `emit_guard_page_checks` now emits one
sequence for Tier-1 tails and Tier-2's inline path: the flag byte is read through the table's address in the
header page (`Memory::JIT_PAGE_FLAGS_OFF`, so the tail embeds no host address), `and`/`cmp` are byte-sized, a
crossing access repeats the same check with its last page (the second pass then sees the same page and leaves),
and failures jump short to the fault exit that follows. About 60 bytes for a 2- to 8-byte access.

Measured (one machine): `qt_test` emits 110.2 bytes per guest instruction instead of 135.7 (-19%); Umamusume's
game process 120.7 instead of 148.1 (150 s to the title, one run each, different block counts). The benchmarks
run at the same speed (this code runs only while checks are on); the gain is fewer instruction-cache lines and
pages per block in large programs, which no benchmark here measures, and no game frame rate was measured.

## The bounds compare gates the software checks (2026-10-26)

With the software-check flag normally clear (next section), its test was the remaining per-access cost of a
guarded scalar load or store: `cmp byte [r10-8],0; jne`, 11 bytes, a load and a branch. Removing it made the
four-access loop below 17% faster (2.74 to 2.28 ns per iteration, five runs each), so the bounds compare now does
both jobs. The header page holds two tables of bounds (`window_size - width + 1`, the first address an access
of that width must not start at): the gate (`Memory::jit_window_limit_off`) and the real bounds
(`jit_window_bound_off`). `Memory::set_software_checks` writes 0 into every gate before the flag goes up and
restores them after it comes down, so `cmp addr,[r10+gate]; jae` sends every address, 0 included, to the checked
path while some page needs it. That path compares with the real bound (`jae` to the fault exit) before the page
flags, then rejoins the access. An `LDAR`'s alignment check now precedes the gate because the checked path rejoins
after it. `emit_window_bound_cmp` returns the condition: `jae` for a table, `ja` for the `emit_window_limit`
fallback (a width without an entry, which also keeps the flag test). `emit_load_mem`/`emit_store_mem` read the
gate too; their C slow path checks everything. Other emitters (pairs, vectors, atomics) still test the flag.

Measured (one machine, against the previous commit, minimum of five alternating runs): `bench_fib` 10% faster,
`bench_memcpy` 6%, `bench_sort` 5%, `bench_matrix` 3%; `bench_mips`, `bench_dispatch` and `qt_test` within 1%.
Emitted code grew 0.6% (`qt_test`: 134.9 to 135.7 bytes per guest instruction): 11 hot bytes fewer per access,
14 cold bytes more for the real-bound compare. Umamusume ran 150 s to its title with 16 collections. A hot loop
of the same 1,220 bytes also ran about 10% slower at a different offset in its cache line, so microbenchmark
differences of that size need several layouts. `jit_window_bounds` repeats every check while a
userfaultfd-registered page is missing (closed gate); without the real-bound compare the emulator crashes there.

## Direct-call padding, probe order and the emulator pointer (2026-10-25)

A review of the generated code (`BIFROST_JIT_DUMP=1`, bytes through `objdump -b binary
-mi386:x86-64`) found three avoidable costs:

- **Direct `BL` calls saved host flags for alignment only.** The call sequence (`BL_CALL`) pushed
  `RFLAGS` and popped it after the callee, 24 bytes of frame in all, though guest NZCV is in
  `cpu.pstate` and the `add rsp` that follows clobbers the host flags anyway. It now reserves the
  same 24 bytes with `sub rsp,16` after the `WIN_REG` push. On Zen 3 `PUSHF` is 11 macro-ops and `POPF` 37
  (reciprocal throughput 4 and 13 cycles, Agner Fog's instruction tables). `BL_CALL` exists only
  with chain-skip off (`BIFROST_NO_CHAIN_SKIP=1`; under chain-skip `bl_call_disabled_` makes `BL`
  end the block and chain), so the default configuration does not run this path. A throwaway loop
  of one non-leaf call plus two leaf calls took 26.7 ns per iteration before and 15.7 ns after with
  chain-skip off, five alternating runs each. With chain-skip on (the default) it takes 9.7 ns
  before and after; QEMU takes 36.5 ns.
- **The indirect-branch probe tested the call depth last.** A `RET` inside a nested
  `jit_call_helper` (`jit_call_depth != 0`) always misses, but ran about 13 instructions of table
  work first. The depth compare is now the probe's first instruction; the other checks are unchanged.
- **The `Emulator*` lived in the frame, 32 KiB below the saved registers.** Every prologue stored
  it at `[rbp-0x7ff8]` and every exit and helper call loaded it from there, so each nested native
  call touched a second page, 32 KiB (the same L1D set) away. It is now `CPU::jit_emu`, stored by
  every prologue (`emit_store_emu`) and loaded through `RBX` (`emit_load_emu`); a chain edge skips
  the prologue but keeps the CPU. The default-mode call loop above went from 9.7-9.9 to 9.6-9.7 ns
  per iteration (five alternating pairs): about 1%, on a loop that never nests deeply.

Checked: `run_tests.sh --unit --toybox --realworld --quick` (243 of 243) and `--unit --fwd` (178 of 178)
pass. `--unit --no-chain-skip` has two failures, `test_fork_lock_contention` and `test_exec_mt`,
which fail the same way with the previous binary. The `make test-native-simd-helpers` link line lacked
`DecodeCache.cpp` since 62e0fdf6, which stopped `make verify` before its differential gate; it is added.
Not measured: any game, and how often the 16-level `JIT_MAX_CALL_DEPTH` limit unwinds a call stack.

Still open from the same review: the default return path is the indirect-branch probe (about 21
instructions and six loads per `RET`), every exit still loads `RSI` with the emulator pointer that
chain successors no longer read, and `build_ssa` and `lower_ssa` each run `validate_ssa` in release
builds (about 1-2% of a very short cold run, not worth removing a safety net on that evidence).

## Per-block bookkeeping and per-thread dispatch caches (2026-10-24)

Battle Cats (title screen, five runtime processes: the game, the WebView
renderer, GMS, the WebView service, the Play Store companion) used 5.25 GiB
PSS, of which only about 1.1 GiB was guest memory. Per process, `malloc_info`
showed the host heap was live data, not fragmentation (the game 964 MiB, the
renderer 465 MiB, 122-146 MiB in each helper), and `[JIT] code-cache` showed
1.4 GB of live code (the game 555 MB for 709k blocks, about 145 host bytes per
guest instruction; nothing retired).

`[JIT] metadata MiB:` (printed after `[JIT] code-cache`, `Runtime/MemoryStats.cpp`)
now reports the heap behind each per-block container, from container sizes and
capacities with glibc chunk rounding and libstdc++ node layouts. A generated
MT fixture with 29,638 blocks measured 658 bytes per block before the changes
below and 468 after:

- `BlockEntry` groups its fields by size and keeps code-buffer offsets in 32
  bits (`CODE_BUF_SIZE` is asserted to fit): 232 -> 160 bytes, a 176-byte
  instead of 256-byte malloc chunk per `blocks_` node.
- MT keeps no `back_refs_`: `chain_back_references` only refreshes
  `mt_edge_refs_` cells there, Tier-2 redirection returns before using it,
  and retirement clears the same cells through `mt_edge_refs_[victim]`. The
  dispatcher's chain retry refreshes MT edges without consulting it.
- `mt_edge_slots_` (code offset -> edge, one hash node per edge) is gone. An
  `MtEdge` records its slot in what was padding; `mt_slot_edge` scans the
  source's one to three edges in `mt_source_refs_`. `patch_chain` takes the
  source PC, and the Tier-2 sampling revoke matches `trial.sampling_edges`.
- Each thread's inline dispatch cache starts at 256 sets (16 KiB) and
  quadruples, up to the previous 8,192 sets, once it has evicted one target
  per set since its last resize; clearing writes only the current size. An
  app's ~200 threads are mostly idle pools, and 512 KiB each had been about
  100 MiB in the game. The 64 KiB IBL table keeps its size: generated code
  masks with `IBL_ENTRIES`.

Generated code is unchanged. With the new build Battle Cats peaked at
4.41 GiB (the game 1,982 MiB, the renderer 1,084 MiB); its game process
reported 520 bytes of bookkeeping per block (339 MiB: `blocks_` 145, MT edges
and their maps 146, code words 29, thread caches 28 MiB for 230 threads). The
runs differ in length (peaks at 81 s and about 100 s), and part of the drop is
the Play Store companion no longer running (see the Android runtime guide), so
the total is indicative. A hot indirect-call fixture (3,000 targets, 300
rounds) ran in the same time (about 0.26 s) as before. `jit_dispatch_cache_growth`
calls 2,048 targets from four threads while another unmaps code to change the
dispatch generation. The focused JIT/threading suite (77), `make verify` (its
known `jit_bfm_extract` timeout aside) and the MT/Tier-2 scripts pass.
`test_jit_mt_publication` fails intermittently in mode 0 of its self-loop
check, before and after this change (6/200 and 4/200 runs): the preemption
ticker that `enter_multithreaded` starts can end a fresh-lease loop early.

The game's remaining heap besides this bookkeeping (about 500 MiB) is not yet
attributed, and code size is the larger cost.

## Unsigned halfword min/max are native (2026-10-23)

`UMAX`/`UMIN` with 16-bit lanes (`.4h`, `.8h`) took `emit_call_interp` while the byte and
word forms were native: `SIMD_ARITH` had no halfword unsigned min/max. It now emits
`pminuw`/`pmaxuw` (66 0F 38 3A / 3E, SSE4.1), the same host-feature gate as the word forms
(`pminud`/`pmaxud`); a host without SSE4.1 still takes the interpreter step. Unsigned
halfword clamps are common in 16-bit pixel and audio code, and one interpreted step
costs about 130 ns here, which also forces the whole block out of the vector cache.

A pixel-style loop with four interpreted vector ops (`umax`, `umin`, `urshr`, `srshr`, all
`.8h`, 2.6 million iterations each) took 1.38 s; with the two min/max forms native it takes
0.64 s (three runs each, 0.07 s without the vector ops; the interpreted inventory from
`BIFROST_FALLBACK_PROFILE` no longer lists them). `Tests/Unit/jit_simd_minmax.c`
checks UMAX/UMIN/SMAX/SMIN for every lane size and both widths, with Rd distinct from,
equal to Rn and equal to Rm, against a lane model written from the Arm ARM pseudocode
(432,000 checks; edge values plus random lanes, Q=0 results must clear the upper half).
The model passes under QEMU, the interpreter and the JIT, and under `BIFROST_JIT_VERIFY=1`.

## Pixel and media integer forms are native (2026-10-23)

A profile of the English Umamusume client and `Scripts/Testing/simd_coverage.py` (22,739
FP/SIMD words that stepped the interpreter) listed integer NEON forms that image, video and
UI code uses constantly. One interpreted step costs about 130 ns and, because a block holding
one cannot use the vector cache, drags every neighbouring instruction down with it. These
forms are now native kinds in `Tools/CodeGen/native_simd.txt` (spec row, `run<K>` reference
body, inline emitter):

| Form | Kind | Inline sequence (XMM0-2 scratch only) |
|---|---|---|
| `SHADD/UHADD`, `SRHADD/URHADD`, `SHSUB/UHSUB` | `HalvingAdd` | bytes/halfwords through `pavgb/pavgw`; words with shifts |
| `SRSHR/URSHR` (vector; scalar D takes the helper) | `RoundShift` | see below |
| `RSHRN/RSHRN2` | `NarrowShift` (rounding bit 11) | `(x >> s) + ((x >> (s-1)) & 1)` in the source lanes, then the `SHRN` narrowing |
| `CMTST`; `CMGT/CMGE/CMLE/CMLT #0` | `TestBits`; `CompareZeroInt` | `pand` + `pcmpeq`; `pcmpgt` against zero, GE/LE inverted |
| `MUL .8b/.16b`, `MLS` | `MultiplyAdd` | the existing byte-multiply sequence, then optional accumulate or subtract |
| `SABA/UABA` | `AbsDiffAcc` | `max - min` (unsigned bytes and signed halfwords are SSE2, the rest SSE4.1) |
| `REV32`, `REV16` | `Reverse` (was `Reverse64`) | word shuffles and a byte swap |

Exact identities the emitters rely on (each checked by the tests below):

- `(a + b + 1) >> 1` is `pavg`. `UHADD = ~pavg(~a, ~b)`, `UHSUB = pavg(a, ~b) ^ S`, and signed forms bias
  by the lane sign bit `S` (`SRHADD = pavg(a^S, b^S) ^ S`, `SHADD = pavg(a^M, b^M) ^ M` with `M = ~S`,
  `SHSUB = pavg(a^S, b^M) ^ S`). 32-bit lanes use `(a>>1) + (b>>1) + carry` with the right shift kind.
- `RShr(x, s) = ((x >> (s-1)) + 1) >> 1`, which `pavgw` evaluates without the overflow that adding the
  rounding constant first has in a full-width lane; unsigned bytes widen to words first, signed ones
  sign-extend, round and `packsswb` back (the result is at most 128 in magnitude). Other lanes use the
  `(x >> s) + ((x >> (s-1)) & 1)` form. A signed 64-bit `SRSHR` needs `psraq` (AVX-512) and takes the helper.
- The `RSHRN` rounding constant cannot be added in the source lane (`0xffff + 0x80` overflows); the bit form is
  exact.

`native_simd_inlinable` declines what a host cannot do: signed 64-bit and scalar rounding shifts, `CMGT..#0`
on 64-bit lanes without SSE4.2, and `SABA/UABA` forms needing SSE4.1; those run the helper.

**What was checked.** `Tools/CodeGen/native_simd_expected.txt` gained 689 QEMU hashes (1,480 to 2,169
encodings); `jit_native_simd_gen` passes all of them in the JIT and interpreter. Because the JIT inlines these
kinds, the new host test `make test-native-simd-helpers` (also run by `make verify`) calls every `run<K>` body over
the fixture's inputs and compares with the same hashes: 2,169 pass, and it fails when a hash is altered.
`Tests/Unit/jit_simd_pixel.c` (376,104 checks) and `jit_simd_round.c` (158,628) compare against lane models
that compute in 128-bit integers: byte lanes see all 65,536 operand pairs (or all 256 values at every shift),
wider lanes edge values and random data, with Rd distinct from, equal to Rn and equal to Rm, plus hot loops that
chain 14-16 live vectors and carry accumulators. They pass under QEMU, the interpreter, the JIT and
`BIFROST_JIT_VERIFY=1`. Nine deliberate single-point defects in the emitters (wrong `pavg` width, swapped
`max`/`min`, dropped rounding bit, wrong constant, un-inverted `CMTST`, `MLS` adding, ...) and a dropped
`Vd` read declaration for `SABA/UABA` in `vec_inst_operands` were each caught. A dropped `Rm` read declaration
for `CMTST`, `HalvingAdd` or `SABA/UABA` was not, in loops where the operand is live into the loop or rewritten
at its end; I did not establish why, so those declarations rest on review.

**Measured.** The four-op pixel loop of the previous section (`umax`, `umin`, `urshr`, `srshr`, `.8h`, 2.6
million iterations each) now takes 0.070-0.075 s, from 1.28-1.34 s at `e7ed1b3c`, the commit before this work (QEMU 0.05-0.10 s on the
same machine, noisy); `BIFROST_FALLBACK_PROFILE` lists nothing for it. That is one synthetic loop, not a game frame
time.

**Still interpreted** (from the same sweep): the saturating family (`SQADD/UQADD/SQSUB/UQSUB` on word and
doubleword lanes, `SQSHL/UQSHL`, `SQSHRN` and the other saturating narrowing shifts, `SQXTN/UQXTN` on wider
lanes, `SQDMULH/SQRDMULH`, `SQABS/SQNEG`), the register rounding shifts (`SRSHL/URSHL/...`), `CLS/CLZ`, `PMUL`,
`URECPE/URSQRTE`, scalar-D variants of several shifts, `SRSRA/URSRA` scalar and the 64-bit lane
`SSHR/SSRA/SRSRA`. They keep the interpreter's correct but slow path.

## Single-thread self-loop reconcile is out of line (2026-10-23)

`BIFROST_JIT_VERIFY=1` showed `v28` taking `v27`'s value after a loop with 14 live vector registers. The
vector allocator keeps 13 XMM registers (`xmm3`-`xmm15`); the 14th value shares a demand slot, and the loop
back-edge reconciles that layout (store the dirty demand value, reload the entry value). The single-thread
back-edge emitted that reconcile *before* its patchable `jmp` slot. Differential replay unpatches the slot, so the
reconcile ran and the following exit still wrote back for the layout at the branch: `xmm15` held `v27` but was
stored to `v28`'s slot. A clean build of `e7ed1b3c` shows the same divergence with only instructions that
were already native (`mla`, `eor`, `movi`), so this predates the new kinds; a patched slot (every production run)
never reaches that exit. It surfaced when a new vector-pressure loop first ran under the differential gate.

`emit_selfloop_reconcile_stub` now emits the reconcile after the exit, patches the slot to the stub, and the stub
jumps to the body (the MT edge already ordered its checks ahead of the reconcile). When no reconcile code is
needed the slot still jumps straight to the body and nothing changes. A 12-accumulator `mla` loop (16 live vectors,
a non-empty reconcile) grows by the 5-byte `jmp` and runs the same: 0.416 s against 0.417 s over five alternating
runs against `e7ed1b3c`. `Tests/Unit/jit_vec_pressure_loop.c` is the focused regression (one divergence
before, none after, under `make verify`).

## Bitfield moves use immediate shifts and the allocator's register (2026-10-21)

`UBFM`/`SBFM` (ubfx, sbfx, ubfiz, sbfiz, lsl, lsr, asr, uxt*, sxt*) were emitted
through `RAX`, `RCX` and `RDX`: the source was staged in `RAX`, the general case
rotated through `CL` and built its mask with a `movabs` into `RDX` (a `ubfx` was
six instructions; every `lsl` also built a full mask that its shift made a
no-op). The emitter now works in the register `result_reg` chooses, like the
immediate shift ops, and uses only immediate forms:

- extract: `shr` + `and r32, imm32` (a `movzx` for 8/16 bits, `mov r32, r32` for 32,
  `shl` + `shr` for 33..63 bits), or `shl` + `sar` for the signed form;
- insert: the mask is skipped when `imms + 1 == immr` (a plain `lsl`), and
  `sbfiz` is `shl` + `sar`;
- 32-bit forms use 32-bit instructions, so the input's upper half is ignored and the
  output's is zero. `movzx r32, r8` always has a REX prefix (without one, registers
  4..7 mean `AH..BH`; the allocator pool is `RAX RCX RDX R8 R9 R11-R15`).

Measured on CoreMark (`perf stat`, 40,000 iterations, matched builds, three
alternating pairs): 1,578k -> 1,506k host instructions per iteration (-4.6%), 395k
-> 359k cycles (-9%), IPC 4.0 -> 4.2; 11.4k -> 12.65k iterations/s with every CRC
valid. The instruction saving is small; most of the cycles come from removing
spill/reload pairs the forced `RAX` caused (`mov [rbp-..],rax ... mov rax,[rbp-..]`).

`Tests/Unit/jit_bfm_extract.c` checks all of it: every `immr`/`imms` pair, both widths
and signedness, aliased and distinct registers, twelve inputs each, and a register-pressure
section that keeps 0-9 temporaries live so the result lands in the later pool
registers. Its expected values follow the Arm ARM `DecodeBitMasks` pseudocode, and the
test passes under QEMU and the interpreter (3,102,720 checks). The pressure section
exists because the first version, without it, still passed after the REX bits for
`R8`-`R15` were deliberately broken; random programs caught that bug (14 of 153) and
the extended test now does too. Random-program differential testing (compiler-generated
bitfield code against QEMU, 420 programs at -O1/-O2/-O3) also passes. These cover
`UBFM`/`SBFM` only; other emitters that force fixed registers were not changed.

## Branch flags, immediates and Q pairs (2026-10-20)

The two remaining weak spots of the game-style set were a pointer-chasing loop
(0.64x of QEMU) and a 64-byte struct copy (0.51x). Their generated code
(`BIFROST_JIT_DUMP=1`) showed five separate problems, each general.

- **Q-register pairs.** `ldp q`/`stp q` were still the only pairs on the old software
  guard (about 25 instructions per 16 bytes: push/pop, a window compare, a page-flag
  table walk, and a slow-path call). `emit_memory_guard` treated every pair as a whole
  instruction. A Q pair is two independent 16-byte accesses (no register can alias the
  base, a load writes only its own register, a store only memory), so a restart after a
  fault on either half repeats the first harmlessly, as for the GPR and S/D pairs. They
  now take the recoverable native guard like `ldr q`. Struct copy 753 → 316 ns/iter
  (QEMU 395).
- **Flags a branch only reads.** A block that is just `b.cond` loaded NZCV from `cpu.pstate`
  into host flags (14 instructions) and then stored the same flags back to `pstate` on
  both exits (9 instructions each). `flags_match_pstate_` records that the host flags
  were loaded by a BRCOND and no setter has run since; `clobber_flags`,
  `materialize_flags_to_pstate`, the BRCOND exits and the call paths then emit no store
  (`host_flags_match_pstate()`, public Tier-1 compiles only; every flag setter clears it).
  `pstate` holds the same NZCV; the loader ignores the stored marker bit.
- **Single-flag conditions need no host flags at all.** EQ/NE (Z), CS/CC (C), MI/PL (N)
  and VS/VC (V) on flags that are still in `pstate` are one `test dword [pstate], mask`
  and a branch: nothing is loaded, flushed or stored. The `b.eq` block of the chase loop
  went from 251 to about 100 bytes. HI/LS/GE/LT/GT/LE keep the loader.
- **Immediates for flag setters.** `ADDS`/`SUBS` (so `cmp`/`subs`/`adds` with a constant) and
  their `fold_ahead_kind_` pre-scan now fold a constant second operand into
  `cmp/sub/add r, imm` (32-bit form: any constant; 64-bit form: imm32 sign-extension fit;
  CMN keeps the generic path), as `ADD/SUB/AND/OR/XOR` already did. No `mov r, imm`, no
  register held for it.
- **Zero extensions that cannot do anything.** `Optimize.cpp` Pass 0b tracks scratch vregs that
  provably fit N bits (a load of N/8 bytes, a smaller ZEXT, a small IMM, a 32-bit
  ADDS/SUBS result, AND with such a value, OR/XOR of two) and turns a ZEXT to N or more bits
  into a copy that Pass 1 propagates away. The 32-bit ADDS/SUBS claim rests on the one emitter
  both tiers share using the 32-bit x86 form; the load claim on `LOAD_MEM` zero-extending.
- **A spill on the load chain.** `compile_guarded_mem` called `clobber_flags()`, which flushes
  and drops RAX, RCX and RDX because `emit_materialize_flags` used to clobber all three. It now
  overwrites RDX only (it saves and restores RAX, never touches RCX), and that path, which
  chooses registers through the allocator, passes `rdx_only`. In the chase loop the chased
  pointer (RAX) was stored to the stack and reloaded in front of the next load: a store-forward
  on the dependent chain. Other callers keep the three-register contract.
- **Measured (same machine, `HEAD` against this tree, minimum of seven runs, QEMU for
  reference).** Pointer chase 1,905 → 1,282 ns/iter (QEMU 1,177), struct copy 753 → 316
  (395), array bounds 2,350 → 1,862 (3,087); the others within noise of the earlier
  checkpoints. Against QEMU the whole 13-kernel set is now faster on twelve, 0.92x on one.
- **Checked.** `jit_branch_flags`: every condition against all sixteen NZCV values (MSR in the
  previous block), five-branch chains each in its own block on CMP and on ADDS flags ending in
  MRS (the flags must reach `pstate` unchanged on every edge), and LDP/STP Q copies of sizes
  32..1,024 bytes at every 16-byte source offset into page-crossing destinations. It fails
  with the clean-flags bit left set after `ADDS`/`SUBS` (checked). `jit_imm_flags_zext`: seven
  arithmetic immediates of both widths for SUBS/ADDS/CMP/CMN and logical immediates for TST/ANDS,
  against 22 values with garbage in bits 63:32, W results and 32-bit loads feeding 64-bit consumers, 64-bit results read back
  through W operations; one hash, QEMU's, equal on the JIT, the interpreter and the old build;
  it fails when a 64-bit `subs` is treated as a 32-bit result (checked). `jit_host_fault`
  gained Q-pair probes (second half unmapped, a store pair, an unmapped pair) and passes under
  QEMU, the new JIT and the old one. `make verify` (95 fixtures, 8 threaded), 155 unit tests
  (also `--no-chain-skip`, `--no-jit`, `--fwd`), Toybox and real-world (65), the MT/Tier-2/cache
  scripts, zstd and `generated-check` pass.
- **Not done.** Three loads from one base each keep their own bounds and software-check guard
  (five instructions). Sharing one check is only sound if it also rules out address wrap-around
  between the offsets, and the sticky software-check byte must not be hoisted across a loop
  iteration; left alone. `STORE_REG` is still write-through (about seven stores per iteration
  of the chase loop), the flags of a `subs` are stored before the next guarded access because
  the access may fault, and no game ran.

## Native exclusive loads and stores (2026-10-20)

An LL/SC loop (`ldaxr; add; stlxr; cbnz`, what every non-LSE `atomic_fetch_add`,
refcount and spinlock compiles to, and what the outlined `__aarch64_*` helpers
fall back to) cost about 65 ns per operation against QEMU's 15, and `stlr` 20 ns
against 3 (`atom_llsc`, below). LSE atomics were already native and level with
QEMU (2.4 ns). Each of `ldxr`, `stxr` and `stlr` was a C call that took a
`std::mutex` shard, looked an address up in an `unordered_map<addr, vector<CPU*>>`
and registered or erased the CPU in it (heap allocation included).

- **Monitor.** `System/Core/ExclusiveMonitor.hpp`: a process-wide table of 2,048
  cache-line-sized bucket words, hashed from the 8-byte granule (`kHashMul`, 32-bit
  arithmetic on the low address bits, which the generated code repeats). A word is a
  lock bit and a version. A reservation is the CPU's tag (address, size, loaded value)
  plus `CPU::excl_ver`, the bucket version read before the value at LDXR time.
  STXR locks the bucket, requires the version to still match, compare-and-swaps the
  loaded value, then unlocks (with a version bump if it wrote); STLR locks, stores and
  unlocks with a bump. The bump is one `add` on the locked word (bit 0 carries into
  the version), so a reader that sees a version also sees the write behind it.
  A collision or an unrelated write only makes a store-exclusive fail spuriously, which
  the architecture allows. Plain stores and LSE atomics do not bump, as before; the
  value compare covers them. The interpreter (`LDXR/STXR/STLR`, `LDXP/STXP`), the C++
  helpers (`jit_ldxr/jit_stxr/jit_stlr`, now only the slow path) and the native
  sequences all follow it; the old shard structures, `excl_remove_cpu` and the LSE/CASP
  shard locks are gone (LSE RMW and CASP were already host CAS loops).
- **A first version without a lock failed, on real parallelism only.** Bumping the
  version before the write and checking it in a `lock xadd` ahead of the
  `lock cmpxchg` left a window as wide as a cache miss on the contended word, in which
  other CPUs completed whole pop/push transactions, so recycled pointers passed the
  value compare (a corrupted LIFO; QEMU shows the same). It passed pinned to one host
  CPU. Holding the bucket across check and write, as the old mutex did, closes it.
- **Native code.** `CodeGen/Integer/Atomics.cpp` inlines the protocol (a handful of
  fixed registers, flags clobbered): LDXR is the version read, a guarded load and the
  tag stores; STXR the tag checks, `lock bts` on the bucket, version compare,
  `lock cmpxchg` and an unlock; STLR the lock, a store and the unlock. The access is a
  registered fault site (the exclusive ops now take the recoverable guard that
  `LOAD_MEM`/`ATOMIC` use), and its recovery stub first releases the bucket, then
  continues to the generic stub that steps the interpreter over the instruction under the
  same protocol. A contended lock calls `jit_excl_lock_slow` (spin, then `sched_yield`).
  Configurations without fault sites keep the helper calls.
- **CLREX did nothing, in both engines.** The decoder only recognised `clrex` with
  CRm=0 (`D503305F`); the assembler's plain `clrex` is CRm=15 (`D5033F5F`), which fell
  into the hint range as a NOP, and the JIT translated even a recognised CLREX to a NOP. So
  `ldxr; clrex; stxr` succeeded where QEMU's fails. The decoder now takes any CRm and
  the JIT has a native `CLEAR_EXCLUSIVE` op (one byte store to `excl_tag_valid`).
  This was found by comparing the new fixture with QEMU value by value; the old build
  fails it too.
- **Measured (same machine, `HEAD` against this tree, QEMU for reference).**
  `fetch_add` 68.2 → 11.3 ns/op (QEMU 17.7), `cas` 64.8 → 13.1 (20.8), `xchg64`
  62.9 → 8.8 (14.8), `ldar/stlr` 20.5 → 3.6 (2.7). The game-style `atomics` kernel
  (outlined LL/SC helpers, two per iteration) 128,537 → 22,160 ns/iter, minimum of six
  runs (QEMU 29,026). Four threads on separate counters 245 → 4.4 ns/op (QEMU 3–4);
  four threads on one counter 250 → 158 (QEMU 70: it contends one cache line, this
  two, the bucket and the data). LSE results are unchanged.
- **Checked.** `jit_llsc_native` (new): every width and acquire/release form of
  LDXR/STXR with no reservation, another address, CLREX, a success, a plain store of a
  different value and a replaced reservation, release/acquire accesses and LDXP/STXP:
  one hash over 2,492 values, identical under QEMU, the JIT and the interpreter. Four CPUs
  with exact totals: LL/SC counters of each width, a spinlock from `ldaxr/stxr` and `stlr`,
  cells sharing a cache line, and an ABA-prone LIFO (eight recycled nodes) that fails with
  the version check removed (checked) and under QEMU. Faults: `stxr` to a read-only page,
  `ldaxr` from a PROT_NONE page, `stlr` to a read-only page (each raises SIGSEGV once and
  the loop completes), and no stale reservation after a signal. `jit_host_fault` gained
  faulting `ldxr/ldaxr/ldaxrb/stlr/stlrh` probes. `make verify` (93 fixtures, 8 threaded
  oracle runs), 153 unit tests (also `--no-chain-skip`, `--no-jit`, `--fwd`), Toybox and
  the real-world filter (65), the MT/Tier-2/cache scripts, the zstd regression and
  `make generated-check` pass; six copies of the new fixture running at once on four
  threads each also passed.
- **Not covered.** Reservations never crossed OS processes (a process-local table, as
  the shard mutexes were) and still do not. A spinning waiter whose lock holder is
  descheduled burns its time slice (it yields after 2,048 spins) where the mutex slept.
  An ASan build was not available. No game ran.

## Scalar FP loads and stores keep the XMM cache (2026-10-20)

`BIFROST_JIT_DUMP=1` of a double-precision loop (`ldr d1, [x0, x2, lsl #3]`,
`fdiv`, `fmul`, `fnmsub`, `fadd`) showed no register cache at all: every FP
operand was loaded from `cpu.v_lo`, the result stored back, and a zero stored to
`cpu.v_hi`, about six memory operations per instruction. The cause was one op.
`IR/Translate/Memory.cpp` lowered `ldr`/`str` of B/H/S/D (and S/D `ldp`/`stp`) to
`LOAD_MEM`/`STORE_MEM` plus `SIMD_LDST`, which no cache admits
(`fp_cache_compatible_op`, `vec_inst_effects`), so any block holding a scalar FP
load or store was disqualified, and real float code is full of them.

- **Lowering.** A scalar load is `LOAD_MEM` then `FMOV_G2F` (Vd.lo = value, Vd.hi =
  0; the load zero-extends B/H/S into the register); a scalar store is `FMOV_F2G`
  then `STORE_MEM`. Both FMOVs already had cache-aware code and the same
  architectural effect as the old pair, and the write still follows the load, so a
  faulting load leaves Vd unchanged. Pair loads still complete both loads before
  writing either register.
- **Cache side.** `vec_inst_effects` lists `FMOV_F2G` as a read of its FP source, and
  `emit_fmov_helper` reads a pinned XMM for it in the full vector cache as well
  (it previously did so only in the lo-only scalar cache; the full cache treated the
  op as a synchronization boundary, so no such block reached that path).
  `FMOV_G2F` no longer moves its source into RAX (spilling RAX's occupant) before
  testing for a pinned destination, and in the full cache it skips the zero-upper
  instruction `MOVQ` makes redundant.
- **Measured (same machine, `HEAD` against this tree, minimum of five runs of the
  game-style kernels, a game running alongside).** Double-math loop 6,114 → 2,880
  ns/iter; float `sqrtf`/`floorf` loop 14,186 → 7,649; int16 PCM-to-float mix 12,205
  → 7,199; an entity-update loop with calls (`kern`) 0.179 → 0.160 s. Against QEMU's
  user-mode emulator on the same kernels that is about 6.3x, 4.8x and 3.2x faster
  (it was about 3x, 2.6x and 1.9x). Checksums match QEMU.
- **Not done.** Each scalar write to a cached register still stores a zero to
  `cpu.v_hi` in the lo-only cache. Deferring it to the writeback is only correct
  for registers statically dirty at that point (a loop-carried register may still
  hold a vector's upper half on the first trip), and every publication site would
  need to know; not attempted. Replacing the reg-reg `movsd`/`movss` copies with
  `movaps` (they merge into the scratch register, a false dependency) was measured
  and was within noise, so it was not kept. (2026-11-28: both are done now, see "Scalar float blocks
  in the vector cache" at the top; the copies were within noise here because the zero store's `pxor`
  already broke their chain.) Tier-2 is off by default.
- **Checked.** `jit_fp_ldst_cache` hashes the architectural result, upper lanes
  included, of compiler-generated D/S loops (arithmetic, conversion, compare, struct
  fields) and of B/H/S/D loads, stores and pairs (offset, pre- and post-index) into
  registers preloaded with ones, plus more live FP registers than the cache holds;
  its three hashes are QEMU's. `jit_host_fault` gained `ldr d0/d8/s8/h8` and
  `str d8/s0` probes: `d8` is written just before the faulting access and must keep
  its value, also when it is the load's destination. `make verify` (93 fixtures, 7
  threaded), 152 unit tests, the MT and Tier-2 scripts and the zstd regression pass.
  Not run: an ASan/UBSan build (`make debug` fails on a missing Vulkan video header
  in `WindowStats.cpp`, unrelated), and no game.

## Dead NZCV stores at block exits (2026-10-20)

A conditional branch that leaves with live host flags stores them to `cpu.pstate` on
each exit (`lahf; seto; and; imul; and; xor; mov; pop`, nine instructions that also
clobber RAX/RCX/RDX). In a loop of `ldr; add; add; cmp; b.le` followed by `cmp; b.ne`
the fall-through exit's successor starts with `cmp`, which rewrites all four flags, so
the store was dead on every iteration. The earlier rule (see "Bitfield insertion and
NZCV passthrough") stands: a successor that merely does not read flags proves nothing,
because it may forward them. What can be proved is that the successor *overwrites*
them first.

- **Scan.** `jit_analysis::nzcv_dead_in` (`Compiler/BlockAnalysis.cpp`) reads the first
  six words at an exit target and returns true when a flag-neutral, fault-free integer
  instruction run (moves, ADD/SUB/logical without flags, bitfields, shifts, multiplies,
  divides, bit counts, ADR/ADRP, CRC32) ends in `ADDS`/`SUBS` (so CMP/CMN), `ANDS`
  (TST) or `FCMP`/`FCMPE`. Anything else ends it as live: a flag reader (`b.cond`,
  `csel`, `adc`, `ccmp`, `mrs`), any branch, call or system instruction, a load or
  store (it can fault, and a guest signal frame must show the flags), and any
  unrecognized word. It is a fact about the guest instructions, so it holds however
  they run (chained, dispatched or interpreted).
- **Use.** `FrostJIT::exit_flags_dead` reads the words straight from the guest window,
  only from pages that are mapped, executable and not userfaultfd-missing (it predicts
  code that may never run, so it must not populate a page or fault), and
  `clobber_flags(dead)` / `materialize_flags_to_pstate(preserve, dead)` update the
  allocator exactly as for a store but emit none. Sites: both `BRCOND` exits (and the
  HI/LS carry-inversion that went with the store), `CBZ`/`CBNZ`/`TBZ`/`TBNZ` (whose
  single store feeds both exits, so both targets must overwrite), a block-limit
  fall-through and a direct `B`. A taken self-loop back-edge uses it too, in MT as
  well; the earlier loop-carry shortcut for single-threaded loops is unchanged.
- **Dependency.** The words a dead verdict used are recorded per block
  (`BlockEntry::flag_deps_off/count`, an append-only `flag_dep_table_` like
  `code_words_`; the entry itself must stay small, see below). They are
  invalidation dependencies like `inlined_ranges_`: overlapped by `invalidate_range`,
  indexed by `remember_code_granules`, checked by `staged_entry_invalidated`; and
  `block_code_unchanged` also requires their words to match and their pages to stay
  executable, so cache maintenance and `mprotect` that leave the words alone still keep
  the block. Only dead verdicts are recorded; a live verdict is always safe. Private
  Tier-2 sampling copies never predict (nothing tracks their dependencies). Differential
  verification skips its NZCV comparison for a block that did this
  (`skips_dead_flag_store`).
- **Policy change in MT.** The bounded MT self-loop section says expiry or revocation
  of a back-edge commits carried state including flags, and `jit_mt_publication`
  checked that for `add; add; subs; b.ne`. Where the loop head overwrites the flags
  first, an expiry exit now leaves the entry flags in `cpu.pstate`: nothing guest code
  can run observes the difference, but a signal frame taken at that exit, or a debugger,
  would show them. The check now expects the entry flags for that loop and still
  expects the committed carry for the loop whose head reads it (`adcs`).
- **Cost found on the way.** The first version stored the dependencies in a vector inside
  `BlockEntry`; the call-heavy `atomics` kernel (two helper calls per iteration, each a
  table lookup) slowed 7% with identical generated code. `BlockEntry` is read on every
  dispatch lookup, so variable-size per-block data goes to side tables; with them out of
  line the kernel matched `HEAD` again.
- **Measured (same method as above).** `array_bounds` (IL2CPP-style) 2,337 → 2,211
  ns/iter, `switch_dispatch` 18,910 → 17,567, pointer chase flat; the effect is the
  nine instructions on exits whose successor begins with a compare, so it is a few
  percent of such loops, not a large one. A successor that starts with a load keeps
  the store (the load can fault); that excludes the loop head of most real loops.
- **Checked.** `jit_flags_exit_dead`: fall-through and taken successors that overwrite
  or read the flags (MRS, CSET, CCMP, ADC, a load), flag-neutral instructions before the
  overwrite, B.HI/B.LS after `adds` (the carry inversion), CBZ/TBZ with one or both
  successors overwriting, a direct `B`, FCMP/FCMPE as the overwriter, and a warmed block
  whose successor, on another cache line, is patched to a NOP and back (the block must
  be retired; unchanged maintenance may keep it); the same values under QEMU, the
  JIT, the interpreter and verify mode. Three deliberate breakages each fail it (no
  dependency overlap, no dependency word check, flag readers treated as neutral).
  `make verify` (93 fixtures, 7 threaded), 152 unit tests (also `--no-chain-skip`,
  `--no-jit`, `--fwd`), Toybox and the real-world filter (65), the MT/Tier-2/cache
  scripts and the zstd regression pass. Untested: an ASan build, and any game.

## Flag setters no longer save dead flags (2026-10-20)

A 5-instruction byte-count loop (`ldrb; cmp; cinc; cmp; b.ne`) compiled to 467
bytes and about 55 host instructions per iteration, and ran only 1.04x faster than
QEMU's user-mode emulator. Its first `cmp` feeds `cinc`; the second `cmp` rewrites
all of NZCV. `ADDS`, `SUBS` (so `cmp`/`cmn`) and `TST` still called
`clobber_flags()` first, which materializes host flags to `pstate` (`push rax; lahf;
seto al; and; imul; and; xor; mov [rbx+0x110]; pop rax`, nine instructions that also
clobber RAX/RCX/RDX and force spills) before the new setter overwrote them.

A flag setter that rewrites all four flags makes the host flags dead, so
`Compiler/FrostJIT.cpp` now just clears `flags_in_host_` for `ADDS`/`SUBS`/`TST`.
Every earlier reader of the old flags is already emitted (IR order is the ARM
order), and any op that can fault or exit between a setter and the next (a guarded
load, a call) calls `clobber_flags()` itself, so the flags still reach `pstate`
before anything can observe them. `ADCS`/`SBCS`/`CCMP`, which read flags, are not
touched, nor is the partial-write case.

- **Measured.** The loop went from about 55 to about 30 host instructions per
  iteration and from 0.206 s to 0.147 s (three runs each, same machine); a
  float-struct loop 0.25 s to 0.20 s together with the pair change above.
- **Checked.** `jit_flags_overwrite`: CMP/CMN/TST/ADDS over 144 value pairs, the
  first flags read by `cset`/`csel`/`cinc` and the second by `b.ne` and `mrs nzcv`,
  and flags that must survive an intervening load and a plain `add`. It passes under
  QEMU, the JIT, the interpreter and verify mode. `make verify` (90 fixtures,
  7 threaded), 150 unit tests and 9 Toybox tests pass.

## Load/store pairs use the native guarded path (2026-10-20)

Reading the generated code of a game-style loop (`BIFROST_JIT_DUMP=1`, bytes
disassembled with `objdump -b binary -mi386:x86-64`) showed that every `ldp` and
`stp` took the old whole-footprint software guard: for each half, three
`push`/`pop` pairs, a window compare, a page-flag table lookup for the first and
last page, then a second limit compare. `compile_guarded_mem` (the native path:
`lea`, one window compare, the sticky software-check byte, then the access, with
host page protection and registered fault sites) returned false for any
instruction whose class is `LDP` or `STP`, because the pair translation wrote Rt
before the second load: a fault on the second half would restart the pair with
Rt already changed, wrong for `ldp x0, x1, [x0]`. Compilers emit pairs for every
prologue and epilogue, struct copy and float pair, so this was a large share of
guest memory traffic.

- **Translation order.** `IR/Translate/Memory.cpp` now completes both loads of a
  GPR, LDPSW and S/D pair into scratch vregs, then writes Rt and Rt2; writeback
  stays after both. STP already wrote no register before its stores, and a store
  repeated after a fault stores the same data.
- **Guard.** `compile_guarded_mem` no longer excludes pairs.
- **Measured.** The hot 11-instruction block of a float-struct update loop went
  from 3,649 to 3,140 bytes of x86, one access from about 35 host instructions to
  about 7, and the loop from about 0.255 s to 0.21 s (three runs each, same
  machine); QEMU-identical output. A real program with more pairs gains more.
- **Checked.** `jit_host_fault` now probes pairs whose second half faults
  (`ldp x`, `w`, `d`, `s`, `ldpsw`, `stp x` and `d`), a pair whose destination is its
  own base (`ldp x13, x12, [x13]`) and pre/post-index writeback, on four CPUs with
  exact pc, registers and flags, against QEMU; with the ordering change reverted
  the test fails. `make verify` (90 fixtures, 7 threaded), the 150 unit tests,
  the Toybox tests (9) and the real-world filter pass; `test_sandbox_in_root` fails in
  that batch with the old binary too (it passes alone).
- **Not changed, and visible in the same dump:** a float register is written to
  the CPU state for every load (value, plus a zero for the upper half), reloaded
  into an XMM register, and written back with more zero stores, about six memory
  operations per scalar float instruction in a block like this. Tier-2 is off by
  default. Both are the next candidates.

## Inline widening SIMD (2026-10-20)

A `perf` capture of Hungry Shark World (user-space sampling, 499 Hz, one run)
put 8.6% of the first 14 s of samples in `run<NativeSimdKind 24>`: the
`WidenThree` helper, one C++ call per instruction. In a 190 s run it was 1.7%
overall but about 21% of the 5-10 s bucket, which lines up with the game's 3.6 s
freeze after the first window (214 frames skipped at 10.3 s). `WidenThree`
and `PairLong` now have inline bodies in `NativeSIMDInline.cpp`:

- `WidenThree`: S/U ADDL, SUBL, ADDW, SUBW, MLAL, MLSL and MULL, both halves
  (Q = the "2" forms) and every size. The narrow lanes are extended with
  `pmovsx/pmovzx{bw,wd,dq}` (after `psrldq 8` for Q), then `padd/psub{w,d,q}`
  or the multiply for the size: `pmullw`, `pmulld`, `pmuldq` (signed) or
  `pmuludq` (unsigned). The product of two extended lanes is exact in the
  double-width lane, so the low-lane multiplies match the helper. MLAL/MLSL
  load Vd after the product, so every source is read before Vd is written.
- `PairLong`: S/U ADDLP and ADALP. 8- and 16-bit lanes use shifts (`psll`+`psra`
  for signed even lanes, a `psrl` mask for unsigned, `psra`/`psrl` for odd
  lanes) and `padd`; 32-bit lanes shuffle even and odd dwords with `pshufd` and
  extend with `pmov{s,z}xdq`. Q=0 forms zero the upper half of Vn (and of Vd for
  ADALP) first, as the helper reads only the low half.
- Both need SSE4.1 (`WidenThree`; `PairLong` only for 32-bit lanes), as
  `native_simd_inlinable` states; other hosts keep the helper. Scratch is
  XMM0-2, so they stay cache-compatible, and `vec_inst_operands` declares the
  reads: Vm for `WidenThree`, Vd for MLAL/MLSL and ADALP.

Checked against QEMU: the generated `native_simd_gen` fixture (every enumerated
encoding), and `native_simd_alias` extended with 26 forms whose Vd aliases a
source, hash `5dd49e555995750b` (QEMU, old and new emulator, and the
interpreter all agree). A guest loop mixing SMLAL/UMLAL2/SADDL/UADDW2/SMLAL .2d/
UADALP/SADDLP ran 2 million iterations in about 1464 ms with the helpers and
5.2 ms inline, with the same result as QEMU (one run each; an upper bound for
this instruction mix, not a frame time). `make verify` (90 differential fixtures,
7 threaded) and the 150 unit tests pass. Not measured: the effect on the game
itself, which needs a new live profile.

## Inline Select, Dup, ADDV, MLA and FRINT (2026-10-16)

After the FMAX/FMIN fix below, a SpongeBob avatar-switch profile still spent
about 19% of the main thread in native SIMD helper calls for 3-4 seconds per
switch. The helper kinds were MultiplyAdd, ReduceAdd, RoundFp, Select and
Dup. Their inline bodies are listed under
[inline native SIMD kinds](#inline-native-simd-kinds-2026-10-13). They are
cache-compatible: `vec_inst_operands` declares Vm and Vd as reads for
BSL/BIT/BIF and MLA, so the allocator loads the accumulator and selector
before the body reads them. A guest loop mixing these instructions drops
from about 624 ms to 5.3 ms with the same result as QEMU. That loop is an
upper bound for this instruction mix, not a frame-time measurement.

## Vector FMAX/FMIN signed zeros inline (2026-10-16)

A SpongeBob fallback profile over repeated avatar switches recorded 243
million interpreted guest instructions. 56% were FP cold steps, nearly all
vector FMINNM/FMIN/FMAX `.4s`. Their guard sent any lane with a zero result
to the interpreter, so clamps such as `fmax(x, 0)` stepped the interpreter
almost every time. The guard now covers NaN inputs only. Signed-zero ties
are resolved with an equal-lane mask and AND/OR (see the native vector FP
special cases below). The uncached path reloads the first input from
`cpu.v`, which is current there. A loop of zero-heavy FMAX/FMIN/FMINNM
clamps drops from about 302 ms to 5.4 ms with the same result as QEMU.
Scalar FMAX/FMIN still took the cold step for zero results then; that was fixed on 2026-11-24 (see the first section).

The same profile also lists UMIN/UMAX `.8h`, FCVTNU, four-register TBL,
URSHR, FRECPS/FRECPE and plain stores (`stp q`, `stur x`) as interpreted.
These remain fallbacks.

## Cold-path reloads keep vector validity (2026-10-16)

The allocation checkpoint below tracks whether each cached vector slot holds
its current value. Helper clobbers and boundaries leave slots invalid and
memory-authoritative until their next read. Code emitted on a path that the
hot path skips must not change that compile-time state. The FP NaN cold step
(`emit_fp_interp_step`) and the SIMD 16-byte load/store slow paths reload
every pinned slot after their host call. `vec_emit_load_lo_hi` marked each
slot valid, so after an inline scalar FP cold tail the hot path treated
clobbered slots as resident and read stale XMMs. These paths now restore each
slot's validity after the reload. They still reload every slot at runtime:
a vector guard's step writes the destination that rejoins after its commit.

In Android games this corrupted values after a native vector helper (for
example a USHL or BSL helper) followed by a scalar FP operation, and broke
touch input. `jit_vector_cold_step` reproduces it with an inline USHL and a
scalar FADD in a loop. The values were checked against qemu-aarch64. A first
attempt that reloaded only valid slots broke vector guard destinations
(`native_simd_inline` `FCVTL` Inf/NaN rows) and showed as green sprite
corruption; the full suite catches that variant.

## Allocation costs, mixed FP and region layouts (2026-10-16)

This checkpoint supersedes the earlier fixed-layout Tier-2 restriction and
eager fixed-core reloads described in the October 15 sections below.

Both compilers share GPR pin selection: eligible loop-carried registers are
ranked by references, with a penalty for estimated simultaneous temporary
pressure. At most four pin prefixes are scored. Scalar eviction still uses
next use, preferring clean or rematerializable values on a tie. Scratch
constants can be reconstructed with flag-neutral MOVs instead of a spill
home; architectural GPR values retain their publication requirements.
Existing dying-input reuse remains in place.

Vector effects distinguish reads, full writes, scalar recovery reads and
known helper clobbers. A demand-allocated full-write destination reserves an
XMM without loading its old value. Mixed scalar FP/vector blocks use the full
vector cache, including scalar upper-lane clearing. Pure scalar FP blocks
retain the existing lo-only cache. Scalar recovery conservatively keeps the
original destination available until commit. NaN and precise-memory guards
retain their semantic steps and captured pre-commit layouts.

The vector planner scores three core sizes: the maximum legal fixed core,
half that size and demand-only. It estimates loads, writes and next-use
evictions, conservatively charging helpers and loop tails full publication.
Entry-copy savings are not modeled. These are bounded static heuristics,
using instruction references rather than sampled execution frequency; they
are not a global allocator or a host-specific throughput model. The approach
follows the cost/rematerialization concerns in LLVM's
[spill weighting implementation](https://github.com/llvm/llvm-project/blob/main/llvm/lib/CodeGen/CalcSpillWeights.cpp),
without adopting LLVM's allocation pipeline.

Known native Select, RoundFp and VariableShift helpers publish their vector
inputs and any valid resident values whose XMMs the body can destroy. Inline
variable shifts declare XMM0-5 clobbers; C++ calls declare every SysV XMM
caller-clobbered. Written/clobbered values reload lazily on their next read.
Other effects retain full synchronization. These contracts were checked
against the local helper bodies, with the conservative publication rule also
documented by [QEMU's helper interface](https://www.qemu.org/docs/master/devel/tcg-ops.html#helpers).

Tier-2 now admits demand allocation over a complete fused path. Conditional
side exits snapshot vector homes, validity and dirtiness as well as GPR and
flag state. Loop entry can seed demand values read before definition. Taken
backedges publish other dirty values and reconcile the entry layout with
parallel copies, breaking cycles through XMM0. Early eviction must publish a
seeded value potentially written on a previous trip. Copies execute after
MT revocation/lease checks and region trial exits, so those exits still see
their original branch-point layout. External edges continue to publish
canonical architectural state; there are no specialized cross-region entry
variants. Leaf conditional-skip joins retain their complete-layout restriction.
The existing feature gates, opt-outs and immutable MT target cells remain.

`BIFROST_REGALLOC_PROFILE=/tmp/regalloc-%p.tsv` opts into compile-time rows
with guest PC, emitted host range, numeric IR operation, tracked scalar/vector
allocation deltas and synchronization reason. Translation and SSA lowering
preserve instruction provenance; genuinely synthetic operations may have PC
zero. `entry`, `exit` and `cold` rows have `counter_scope=range-only`: their
zero counters are placeholders, not measured zero cost. IR rows have
`counter_scope=ir-delta`. Hand-emitted region branch code can leave gaps;
inline recovery is part of its emitting IR's range, while `cold` identifies
separately emitted tails. This is not exhaustive instruction-level profiling.
The file is append-only, mutex-protected, and expands `%p` for multiprocess apps.

Join host ranges to sampling IPs to distinguish emitted traffic from executed
cost. Counts are static emission events, not dynamic loads or cache misses;
code reuse after a flush requires capture-time correlation. Existing
`BIFROST_REGALLOC_STATS=1` totals now include epilogues and deferred recovery,
with rematerialization and hot/deferred byte counts. Counters belong to each
compiler instead of one process-global object. Compare compile time separately
using the existing `[JIT] compile` statistics. Profiling itself adds overhead.

Five alternating measured replays after warm-up of the captured 31-instruction
Unity block reduced median thread CPU time from 91.012 to 63.127 ms per
million calls (30.6% less) and emitted bytes from 3,128 to 1,463. Complete
vector, NZCV and memory output matches the interpreter and saved QEMU oracle.
The prior fourteen-accumulator FADD/FMLA loops were essentially unchanged;
CoreMark throughput fell 0.6% and zstd compression CPU time rose 0.9% in this
run. CoreMark compilation rose from 14.55 to 15.02 ms and zstd compilation
from 61.75 to 62.41 ms. Other desktop workloads were not stopped. These
measurements do not establish a game FPS or stutter improvement. See the
[validation scope](../../../../Docs/archive/TESTS-history.md#allocator-effects-and-region-demand-layouts-2026-10-16).

## Azur Lane polynomial instructions (2026-10-15)

An installed Azur Lane 9.3.7 loading/download profile exposed byte PMULL in
the interpreter (about 13% of sampled user cycles by disassembly attribution).
The existing native PMULL path covered only 64-bit polynomial products.
The classifier now also accepts precisely the byte PMULL/PMULL2 encodings;
SSE2 widens the selected eight source bytes into halfwords and XOR-accumulates
their shifted products without integer carries. Both inputs are read before
writing an aliased destination. It preserves NZCV and requires no additional
host CPU extension. Other sizes retain the decoder's allocation checks.

The follow-up inventory identified CRC32C as another frequent fallback.
A typed, SSA-classified CRC IR operation handles all eight CRC32/CRC32C
byte/halfword/word/doubleword forms. SSE4.2 supplies native Castagnoli CRC;
IEEE CRC and hosts without SSE4.2 call a generated constant-table backend,
without instruction decoding or interpreter entry. Both preserve NZCV, consume
only the specified input width and zero-extend the 32-bit result. The
portable call preserves the guest window register and live caller-saved values.

Semantics were checked against Arm's
[PMULL](https://www.scs.stanford.edu/~zyedidia/arm64/pmull_advsimd.html) and
[CRC32C](https://www.scs.stanford.edu/~zyedidia/arm64/crc32c.html) pseudocode,
LLVM's [x86 CRC32C definitions](https://github.com/llvm/llvm-project/blob/main/clang/lib/Headers/crc32intrin.h)
and QEMU reference runs. Expanded fixtures pass 10,240 PMULL cases and 8,192
CRC cases, including register aliases, source identity, widths, CRC
polynomials and CRC NZCV/upper-bit behavior. Both fixtures run without any
interpreter entries in the native JIT; the CRC fixture also passes with
SSE4.2 detection disabled in a temporary build.

The final 25-second game capture contained 9,451 samples and zero lost
samples. `jit_interp_step` accounted for 4.45% inclusive sampled user cycles;
`Emulator::step` including direct interpreter dispatch accounted for 6.18%.
Remaining work includes packed FP rounding conversions (notably FCVTNU) and
memory/fault paths; the measured PMULL/CRC encodings were absent from the
fallback inventory. An earlier PMULL-only window measured 2.29% inclusive
`jit_interp_step`; these different workload phases must not be presented as
a controlled speedup comparison. Tracing/inventory add overhead, and the
capture does not establish game FPS, completed login or gameplay. Preserve
exceptional FP and precise-memory fallbacks when reducing this further.

## Inline pixel-conversion helpers (2026-10-15)

`SIMD_NATIVE_EXTRA` now inlines SSHLL/USHLL (including SXTL/UXTL), SHLL,
SHRN and their upper-half forms with SSE2 unpack, shift and pack sequences.
FCVTL/FCVTN between single and double precision use SSE2; half/single
conversions use F16C only after CPUID and AVX OS-state checks. Older hosts
keep the specialized C++ half-conversion helper. Inputs remain intact until
the result commits, including aliased narrowing destinations whose low half
must be preserved. These are the conversion families implicated in the
earlier SpongeBob outfit-repacking investigation.

FP conversion NaNs take the existing guarded ARM-semantic step before any
architectural write, preserving payloads and FPCR.DN. Ordinary values stay
inline. This retains the existing native FP contract: it does not add full
FPCR rounding/flush controls, cumulative FP exception flags or enabled traps.
F16C narrowing explicitly selects nearest-even. Semantics were checked against
Arm's [SSHLL](https://www.scs.stanford.edu/~zyedidia/arm64/sshll_advsimd.html),
[SHLL](https://www.scs.stanford.edu/~zyedidia/arm64/shll_advsimd.html),
[SHRN](https://www.scs.stanford.edu/~zyedidia/arm64/shrn_advsimd.html),
[FCVTL](https://www.scs.stanford.edu/~zyedidia/arm64/fcvtl_advsimd.html) and
[FCVTN](https://www.scs.stanford.edu/~zyedidia/arm64/fcvtn_advsimd.html)
pseudocode; LLVM's
[F16C intrinsics](https://github.com/llvm/llvm-project/blob/main/clang/lib/Headers/f16cintrin.h)
document the host conversion and rounding controls.

The vector-cache scan now admits inline native SIMD bodies confined to
XMM0-2 and 32-bit SCVTF/UCVTF. Shared vector loads/stores read/write pins
when active, and the scan records raw instruction operands and the complete
loop write set. NaN recovery and all exits use existing writeback/reload
contracts. USHL/SSHL's inline body still borrows XMM3-5 and is excluded;
helper-called words, FP-to-integer conversions and more than thirteen distinct
vectors retain the uncached path. Scalar FP and vector layouts remain separate.
The subsequent Tier-1 allocator below supersedes these block-wide pressure
and helper exclusions for ordinary Tier-1 blocks.

Five alternating measured runs per configuration, after one warm-up each,
of a temporary two-million-iteration FCVTL/USHLL/UCVTF/FADD loop gave median
thread CPU times of 99.042 ms before and 4.181 ms after (23.7x throughput).
The new binary with vector caching disabled took 8.895 ms. All output bits
matched an independent QEMU run. These measure this synthetic conversion mix,
not a game speedup, outfit-change duration or GC pause reduction. The heap
alignment issue is outside this change. See [validation](../../../../Docs/archive/TESTS-history.md#inline-pixel-conversion-helpers-2026-10-15).

## Cached integer SIMD (2026-10-15)

The SpongeBob hat-change capture exposed a cost in the allocator's local
boundaries: a sampled Unity block retained only four vectors but synchronized
them around twenty-one operations. Ordinary integer arithmetic, comparisons
and immediate shifts still used architectural memory. Enabling caching around
those emitters increased their loads/stores even without register pressure.

Supported `SIMD_ARITH` and `SIMD_CMP` forms now consume allocated XMM operands
and commit directly to their allocated destinations. Immediate shifts use the
allocated registers; byte shifts, accumulating/rounding shifts and shift-insert
forms use only XMM0-2 as scratch and commit after reading every input. The
operand scan includes the old destination for accumulating and insert forms.
Aliased inputs, signed/unsigned comparisons, Q=0 upper-half clearing and
existing SSE4.1/SSE4.2 guards are preserved. Other hosts keep the existing
uncached paths. The shared effect scan also admits these emitters in Tier-2's
existing fixed region layout; region allocation and promotion policy are
unchanged.

Shift behavior was checked against Arm's [USHR](https://www.scs.stanford.edu/~zyedidia/arm64/ushr_advsimd.html),
[SRSRA](https://www.scs.stanford.edu/~zyedidia/arm64/srsra_advsimd.html) and
[SLI](https://www.scs.stanford.edu/~zyedidia/arm64/sli_advsimd.html) pseudocode.
The [regressions](../../../../Docs/archive/TESTS-history.md#cached-integer-simd-2026-10-15) check the changed
register paths against the interpreter, with independent QEMU guest runs.

Replaying the captured 31-instruction Unity block at guest PC `0x736b0c929c`
through each compiler reduced synchronization boundaries from 21 to 7,
emitted bytes from 4,013 to 3,128 and static vector-file memory instructions
from 358 to 262 (including cold guard/recovery code). The original live
perf-map entry occupied 4,008 bytes; replayed layout is not byte-identical to
the surrounding live code cache. The first USHR alone fell from 148 to 10
bytes, with no cache spill or reload. Remaining boundaries include FP-to-int
conversion, bit-select helpers, narrowing and scalar/structured stores.

Both versions of the complete block match QEMU and the interpreter for the
temporary harness's vector inputs, architectural NZCV and output memory.
Five alternating measured one-million-call runs after one warm-up each gave
median thread CPU times of 681.240 ms before and 91.641 ms after (7.43x
throughput). This is repeated execution of one captured block with controlled
inputs, not a measured hat-change speedup. It does not cover real texture
inputs, surrounding blocks, frame pacing or GC pauses. Scratch traces,
disassembly, the QEMU harness and timing data remain under `/tmp`.

## Tier-1 vector allocation under pressure (2026-10-15)

Tier-1 no longer disables vector retention just because more than thirteen
guest vectors are used or an incompatible operation appears in the block.
A shared operand/effect scan records vector reads, writes and next-use lists.
Blocks that fit retain the existing complete XMM3-15 layout. Larger blocks
rank vectors by use frequency and keep a stable loop core; the remaining
XMMs are allocated on demand. The core size is chosen from the actual
simultaneous operands, rather than a fixed split: a broadcast arithmetic
block can retain twelve vectors, while a multi-register operation can
reserve more demand slots. Instruction operands are protected from eviction;
other demand values are evicted by farthest next use, preferring clean
values on a tie. Dirty architectural values are committed even when their
next block-local use is absent.

Compatible arithmetic therefore keeps register operands under pressure.
Unknown scalar/vector effects and helpers form local synchronization
boundaries: publish the vectors, emit with architectural memory authoritative,
drop demand mappings, then reload the fixed core. Later compatible operations
resume allocation. This does not assume helpers preserve XMM registers or
guess which architectural vectors an unknown operation changes. The
[QEMU helper contract](https://www.qemu.org/docs/master/devel/tcg-ops.html#helpers)
provides the same conservative state-publication precedent; this is not a
claim that the two allocators have identical policies.

Retained ST/MT loop backedges publish only the demand-allocated tail; the
fixed core remains resident. Compile-time mappings stay intact for emitting
the alternate exits. Deferred memory guards now snapshot vector homes,
owners, resident order, active state and dirty bits, so an XMM reused later
cannot corrupt fault recovery. Tier-1 vector NaN steps are also emitted
after the hot code with the captured layout and a continuation after the
native commit. The cold step still sees original aliased inputs, publishes
loop-carried writes and reloads the captured layout.

This does not replace scalar SSA or make vector allocation global across
arbitrary control flow. Leaf-inlined conditional skips retain their complete
fixed-layout requirement at joins; pressure or incompatible effects in such
a block still decline vector caching. Tier-2 uses the shared effect scan
but retains its existing fixed region layout, internal-edge contracts and
inline NaN steps. Region optimization, publication and measured promotion
policy are unchanged. The FMA3/AVX feature gate and cache opt-out remain.

Five alternating measured runs per configuration after one warm-up each,
using two-million-iteration loops and QEMU-checked results, measured:

- Fourteen accumulators updated twice per iteration with FMLA: median
  thread CPU time 44.051 ms before, 37.208 ms after (18.4% higher throughput).
  The final binary with vector caching disabled took 44.590 ms.
- The equivalent simple FADD loop: 34.400 ms before, 36.102 ms after
  (4.9% more CPU time); cache-disabled final binary 34.230 ms.

These show a workload-dependent tradeoff, not a universal speedup or a game
FPS result. Precise cold recovery still consumes generated code space, and
its new metadata/next-use planning has compile-time cost; application cache
size and loading-time benefits are not established here. Temporary benchmark
sources, JSON results and code dumps remain in `/tmp`. See
[validation and scope](../../../../Docs/archive/TESTS-history.md#tier-1-vector-allocation-under-pressure-2026-10-15).

## Tier-1 hot-path code reduction (2026-10-14)

CoreMark profiles attributed 99.4% of samples to generated code; the
dispatch microbenchmark attributed 96%. This batch reduces that code:

- Folded `IMM` operations clear obsolete source/auxiliary operands before
  liveness analysis, allowing dead MOVZ/MOVK intermediates to disappear.
- A scratch ALU result consumed immediately by `ZEXT 32` uses the x86
  32-bit ADD/SUB/AND/OR/XOR/IMUL form. SEXT 8/16 similarly uses MOVSX r32.
  Operand setup keeps its normal width; only the operation encoding changes.
  A following extension needs no instruction when it retains the same host
  register. Tier-2 retains its existing extension path.
- Guarded scalar accesses retain bounds and the sticky software-check test
  inline, with successful native accesses falling through. Tier-1 emits
  page checks and recoverable fault exits after the block, using captured
  GPR mappings, dirtiness and vector dirtiness. Fault-site offsets are fixed
  before code publication. Tier-2 retains inline cold paths.
- Final/taken exits write architectural GPRs without spilling dead scratch
  values; taken-path emission retains allocator state for fall-through.
- Unpatched ST chain-skip slots use one five-byte NOP (`0F 1F 44 00 00`).
  Verification, invalidation and trial revocation restore the whole slot.
  Ordinary frames keep their return slot; MT keeps immutable instructions
  and atomic target cells.
- An existing native entry whose bounded tail branches back to the current
  head no longer forces a split. Cached branch metadata is only a growth
  hint: normal translation fetches and records every word and retains all
  instruction, fallback and IR/vreg limits. This avoids speculative guest
  reads and permits the existing self-loop emitter to retain loop state.

Three interleaved 110,000-iteration CoreMark runs per binary, after one
warm-up each on the final corrected binary, measured medians of 9,049.03
iterations/s for the saved pre-batch binary and 9,893.87 iterations/s after
this batch (9.3% higher).
Every run exceeded ten seconds and validated all CRCs. This measures the
combined batch on one host, not each change separately or game FPS. See
[validation and limits](../../../../Docs/archive/TESTS-history.md#tier-1-hot-path-code-reduction-2026-10-14).

### Dead-code compaction accounting follow-up

The broader Android service probe exposed a `vector::reserve` exception in
`optimize_ir`: DSE counted stores when marking them NOP, then DCE counted
their physical removal again. Clearing folded IMM operands removed more
dead producers, so subtracting the diagnostic removal count from the input
size underflowed. Compaction now reserves its actual retained count and
counts each physical removal once. Repeated optimization also uses the
current pass's retained count, independently of cumulative statistics.
This changes allocation/accounting, not instruction semantics or the
retained IR. The regression and Android validation are recorded in
[TESTS.md](../../../../Docs/archive/TESTS-history.md#dead-code-compaction-accounting-2026-10-14).

## Azur Lane generated-code audit (2026-10-14)

A 20-second GPU-enabled startup capture with JIT symbols recorded 15,470
samples and zero lost samples. Generated guest code accounted for 78.34% of
sampled cycles; guest `libil2cpp.so` accounted for 52.49% and Unity for 10.00%.
Inclusive block translation was about 5.38% and interpreter fallback 3.46%.
These categories overlap and are not additive. The capture preceded the later
login scene's regular UI delays, so it does not identify their cause.

The corrected replay inspected 24 sampled blocks, about 12.13% of sampled
cycles, using the same MT compiler and each library's ELF PT_LOAD mappings.
File offsets must be translated through `p_vaddr + offset - p_offset` before
deriving guest load bias. An initial replay omitted this conversion and
misattributed a 353-byte single conditional branch to the hot guest PC
`0x7353ea1908`. That example is withdrawn: the actual PC is a five-instruction
return sequence and its corrected replay emits 1,619 bytes. A replay does not
reconstruct all live module, cache or entry-order state. Complete emitted byte
counts include cold recovery paths and both branch exits.

Source and emitted-code findings, not implemented optimizations:

- Paired-memory function entry/return blocks at `0x735649f400` (0.35%) and
  `0x735649f4fc` (0.33%) contain seven/nine ARM instructions and emit
  3,457/3,372 bytes. LDP/STP retain repeated inline page checks and address
  spills/reloads instead of the streamlined scalar guard path. Any replacement
  must preserve the whole-instruction footprint and precise writeback state.
- CRIWARE's `0x74057f26dc` (0.77%) contains 32 ARM instructions, 29 SIMD FP
  arithmetic operations and 17 distinct vector registers; the replay emits
  6,239 bytes and 178 vector-state memory operations. An extra DUP-element
  helper and the cache's register ceiling disqualify all-or-nothing vector
  retention. Partial allocation requires explicit aliases, helper clobbers and
  NaN/fault recovery, rather than blindly enlarging the register whitelist.
- Atomic/LLSC/native-extra operations disable legacy forwarding for their
  complete blocks; unsupported SSA contracts also limit optimization. The
  sampled exclusive loop `0x7353eaaf50` (0.40%) and Unity acquire-load block
  `0x734c397984` (0.34%) expose CPU-state round trips around arithmetic.
  Optimizing segments requires modeled barriers, not removal of safeguards.
- `0x735649f688` (0.49%) emits consecutive MOVZX operations for a halfword
  load. The exclusive-loop block also uses ECX/CL plus count masking for a
  constant bitfield rotation. x86 immediate rotate forms are documented in
  [Intel's instruction reference](https://www.intel.com/content/dam/www/public/us/en/documents/manuals/64-ia-32-architectures-software-developer-vol-2b-manual.pdf).

No game speedup is established by these inspections. The estimates of 3–8%
overall improvement for the inspected blocks and 10–25% for broad recurring
patterns assume substantial reductions in their execution cost; they are
extrapolations, not benchmark results. Capture the delayed scene and measure
matched cold/warm frame times before attributing stutter or accepting a fix.

## Scalar FP scratch preservation (2026-10-13)

Scalar ADD/SUB/MUL/DIV, min/max, SQRT and register MOV use XMM scratch
without changing RAX. Their emitter previously evicted RAX's live GPR
mapping anyway. It now retains that mapping, avoiding unnecessary spill and
reload instructions in mixed integer/FP blocks. FNMUL/FABD and FABS/FNEG
still evict RAX before constructing their sign/absolute-value masks.
Guest flags still pass through `clobber_flags`; NaN/zero cold paths retain
the existing interpreter step, which commits and saves/restores live GPRs.
FP upper-lane canonicalization, memory checks and block boundaries are
unchanged. This does not require a new host ISA feature.

An interleaved mixed integer/scalar-FP loop measured 103.516 ms before and
93.049 ms after (15 measured samples per build, first trial of each process
excluded): 10.1% less loop time on this host. Its generated function shrank
from 3,627 to 3,593 bytes, including cold paths. A replay of the profiled
SpongeBob IL2CPP block shrank by seven bytes. These are scoped codegen and
loop observations, not a gameplay FPS result; see the
[validation and limits](../../../../Docs/archive/TESTS-history.md#scalar-fp-scratch-preservation-2026-10-13).

## Base ARMv8.0 FP/SIMD sweep fixes (2026-10-13)

The coverage sweep (`Scripts/Testing/simd_coverage.py`) found these defects;
each fixed group matches QEMU in both engines. Most were interpreter bugs that
the JIT inherited through CALL_INTERP.

- **Wrong results.** CMLE #0 ran as CMEQ #0 (its `sub2` case ignored U).
  JIT UQSUB `.4h/.8h` emitted PMINUB (`66 0F DA`) instead of PSUBUSW
  (`66 0F D9`). USQADD zero-extended Vn. Scalar FCVTMS ran as FCVTZS in
  both engines, because bit 23 (o2) was ignored. URECPE/URSQRTE ran as
  FCMGT/FCMGE #0. AESE ran as AESMC; AESD/AESMC/AESIMC never reached the
  crypto handler, and AESMC/AESIMC transformed Vd instead of Vn. Integer
  by-element `.s` reads Vm from M:Rm. TBL/TBX table registers are always 16
  bytes. Halving and register-shift ops use exact arithmetic (UHSUB of
  `0 - 3` is 254), and the shift amount is `SInt(Vm<7:0>)`. JIT ADDHN2 with
  64-bit lanes uses `pshufd 0x88`.
- **Missing base forms.** Vector and scalar FCVT{N,P,M,A}{S,U}, SQDMULH/
  SQRDMULH, SQDMLAL/SQDMLSL/SQDMULL{2} (vector, scalar, by element),
  SABA/UABA, PMUL, scalar FRECPX and FMAXNMP/FMINNMP. The scalar AdvSIMD
  forms whose pseudocode is the vector operation on one element (scalar
  SQADD..UQRSHL, SSHL/USHL/SRSHL/URSHL d, SQDMULH, FMULX, SUQADD/USQADD,
  SQABS/SQNEG, ABS/NEG d, SQXTN/UQXTN/SQXTUN, the doubling multiplies and
  the saturating shift-right-narrow forms) share one table,
  `kScalarLaneForms` in `FloatScalar.cpp`. Each row runs the vector
  encoding on scratch v0-v2, with element 0 holding the operands and other
  lanes zero, so they cannot saturate. Vd gets element 0 and the rest is
  cleared. The scratch registers are restored with RAII, even on SIGILL.
- **FPSR.QC.** The interpreter sets QC for the saturating add/sub, shifts,
  narrows, SUQADD/USQADD/SQABS/SQNEG and doubling multiplies. Native JIT
  SQADD/UQADD/SQSUB/UQSUB (B/H) and SQXTN/UQXTN/SQXTUN compare the result
  with the wrapped or re-widened value and set QC with
  `emit_simd_qc_unless_equal`. It uses PTEST, or PMOVMSKB with RAX saved,
  and changes no live GPR. Both paths were checked; the SSE2 one in a
  temporary build that forced `has_sse41()` off. FP cumulative exception
  flags (IOC/IXC/OFC) of conversions and FMULX are still not modelled.
- **Unallocated encodings now raise SIGILL in both engines.**
  `fp_decode::is_allocated_fp_scalar` encodes the scalar FP group for
  this CPU profile (AT_HWCAP advertises FP, ASIMD, CRC32 and atomics only).
  ftype 10 is reserved except FMOV X↔Vn.D[1]. FEAT_FP16 (ftype 11) keeps
  only the FCVT precision conversions, so FP16 scalar FMOV/SCVTF/FCVT*S,
  which ran with wrong results or only partly worked, now trap.
  `is_unallocated_advsimd_imm` rejects words with bits 23 and 10 set in the
  shift/by-element space. `is_unallocated_advsimd_three` holds the
  three-same and three-different per-opcode size tables, including no
  `.1d`. Handlers reject reserved sizes and fields: compares `.1d`, EXT
  bit 15 and `imm4 >= 8` with Q=0, INS (element) with Q=0, CNT with size 1,
  and SHRN/SSHLL with immh 1xxx. Shift rows in `simd_dp.txt` fix bit 23
  and require Q for 64-bit lanes.

The FMADD-family words in the sweep's "interpreted" bucket are an artifact of
its NaN-heavy inputs: they take the documented NaN cold step. A loop of finite
FMADD/FNMSUB records no fallback, and one with a NaN addend records it only
there. By-element SQDMULH/SQRDMULH/SQDML*L and FMULX remain CALL_INTERP.
`jit_simd_base_forms` covers 139 forms and 30 reserved encodings against QEMU
(see [TESTS.md](../../../../Docs/Development/TESTS.md)). References: QEMU's
[estimate and FRECPX helpers](https://github.com/qemu/qemu/blob/master/target/arm/tcg/vfp_helper.c)
and [helper-a64.c](https://github.com/qemu/qemu/blob/master/target/arm/tcg/helper-a64.c);
Arm [URECPE](https://www.scs.stanford.edu/~zyedidia/arm64/urecpe_advsimd.html).
The x86 saturating opcodes were checked with the host assembler.

## Window limits in the header page (2026-10-12)

Every native load/store bounds-checked its address with `movabs $limit, %reg`
(10 bytes and a scratch register) plus `cmp`. `Memory` now writes
`window_size - width` for widths 1..64 into the readable header page below the
guest window, next to the sticky software-check flag, and
`emit_window_limit_cmp` emits `cmp %idx, disp32(%r10)` instead. Scalar loads and
stores and the guarded native path use it; widths without an entry, and callers
whose `R10` is not the window base, keep `emit_window_limit`. The window size is
fixed when the reservation is created, so the table never changes. CoreMark's
median rose from 8,885 to 9,039 iterations/s (110,000 iterations, three runs,
CRCs valid). `jit_window_bounds` checks that accesses past the window, including
offsets wrapping past zero, still fault with the right `si_addr` for every width.

## Single-instruction extensions (2026-10-12)

`SEXT` 8/16/32 now emits `MOVSX`/`MOVSXD` and `ZEXT` 8/16 emits `MOVZX`
(32 stays `MOV r32`), each straight from source to destination. They replace
a copy plus a `SHL`/`SAR` pair or an `AND` with an immediate and, unlike those,
leave RFLAGS intact, so lazy NZCV no longer has to be materialized around
them. Byte sources always carry a REX prefix, so registers 4-7 encode as
SPL..DIL rather than AH..BH. Other widths keep the shift/mask forms. The
folding pass also turns `AND` with `0xFF`, `0xFFFF` or `0xFFFFFFFF` (UXTB,
UXTH and UXTW operands) into `ZEXT`. A signed 16-bit load into a W register
went from four host instructions to two. CoreMark's median rose from 8,763 to
8,885 iterations/s (110,000 iterations, three runs, CRCs valid).

## Register moves through XZR (2026-10-12)

ARM's `MOV Xd, Xm` is `ORR Xd, XZR, Xm`, so its zero constant is the first
operand. The constant-folding pass only recognized identities (`x + 0`,
`x | 0`, `x ^ 0`, `x & ~0`, `x * 1`, `x & 0`) with the constant second, and
every register move compiled to a zero materialization plus an OR. Commutative
operations now swap a lone constant into src2 first, so moves lower to a copy
that later stores forward directly. W forms keep their separate `ZEXT`, which
clears bits 63:32. CoreMark (110,000 iterations, three runs, CRCs valid) rose
from a median of 8,565 to 8,763 iterations/s. `jit_mov_alias` checks MOV,
ORR/EOR/ORN/AND with XZR/WZR, shifted and rotated sources, W-form clearing and
destination aliasing against fixed results that also pass under QEMU.

## Integer ADDP for every element size (2026-10-12)

A SpongeBob gameplay fallback profile recorded 17.2 million interpreted
instructions in about six minutes; 10.5 million were one `ADDP v.2d`
(`0x4ee6bcc6`). Native integer `ADDP` was byte-only. `SIMD_ADDP` now carries
the element size in `width` and lowers every valid form with SSE2: halfword
sums add each dword's halves, sign-extend the low 16 bits and pack with
`PACKSSDW` (no saturation after sign extension); words use `SHUFPS 0x88/0xDD`
plus `PADDD`; doublewords use `PUNPCKLQDQ/PUNPCKHQDQ` plus `PADDQ`. Q=0 forms
first merge the low halves with `PUNPCKLQDQ`, then pair within that register
and zero `v_hi`. Both sources are loaded before Vd is written. The classifier
excludes the reserved `.1d` form, which keeps raising the interpreter's decode
error. Reference: Arm [ADDP (vector)](https://www.scs.stanford.edu/~zyedidia/arm64/addp_advsimd_vec.html).

## Eight-block superblocks and region vector state (2026-10-12)

Experimental Tier-2 now collects hot paths of at most eight blocks and 256
guest instructions. `BIFROST_JIT_SUPERBLOCK_LIMIT=2..8` selects a smaller cap;
the per-block IR/vreg budgets and region's 4,096-vreg ceiling also apply.
Completed prefixes can end before an unsupported block. Non-head cycles and
paths through an existing region remain excluded. Linear paths are eligible
alongside closed loops, with cross-block scalar SSA, precise side exits and
dependency tracking for every included code range. Tier-2 remains opt-in with
`BIFROST_TIER2=1`; single-thread automatic promotion also requires
`BIFROST_NO_WEX=1`, as before. MT uses immutable generated instructions and
revocable data cells.

`BIFROST_TIER2_TRACE=1` prints concise compiled-candidate and timing-decision
lines. Discovery attempts, per-block paths, admission declines, SSA/allocation
details and duplicate private-sampling code records require
`BIFROST_TIER2_TRACE_VERBOSE=1`, which also enables the concise lines.
`BIFROST_STATS_PERIOD=5` retains periodic compilation/payoff counters; the
Tier-2 `regions` field is an interval count, while measured `keeps`/`rejects`
are cumulative. A compiled candidate is not necessarily a selected region.

Region codegen selects a vector or scalar-FP cache layout over its complete
IR. Cold/chain entries preload that layout; internal edges and ST backedges
retain XMM values. Every external exit, timing-quota exit and memory-fault
recovery commits the region-wide pinned write set. A side exit before the
current iteration's first write must also publish values carried from later
writes on the preceding iteration. Deferred exit emission leaves compile-time
vector dirtiness intact. Existing NaN helper calls reload the pinned layout.
Cache-incompatible mixes and paths using more than thirteen distinct vectors
retain the memory implementation; scalar FP retains its existing partial
pinning policy. This change does not unify scalar/vector caches or extend
the native FPCR/FPSR contract.

Closed-loop timing still measures whole-iteration windows. Linear superblocks
start each arm with enough completed live traversals for at least 128 guest
instructions, growing the quota when baseline time is below 10 us. They exclude
unrelated guest execution between visits. Both private sampling graphs have matching
work probes and timer overhead. Work counts, block fingerprints and exit PCs
must match; eight pairs need a median ratio below 0.97 and six winning pairs.
Invalid/short samples retain Tier-1. Linear sampling is additionally bounded
to 8,192 entries per trial, including CPU-local observation-slot collisions.
Per-traversal timer overhead can hide gains in very short paths, so these
decisions remain conservative rather than guaranteeing application speedup.

A measured losing candidate now re-arms a smaller prefix at the same head:
five-to-eight blocks retry at four, and three-to-four retry at two. A losing
two-block candidate stays in Tier-1. Each retry retires the old head and its
Tier-1 constituents, revokes their sample graph and clears their branch
profiles; fresh translations must warm their entry counters before another
trial. This bounds one search to at most three sizes (normally 8 -> 4 -> 2).
Insufficient or mismatched samples do not trigger size retries. The existing
32 MiB code and two-second compiler budgets apply to every size. A selected
region's phase retirement resets the size preference, while the existing
per-head phase/terminal-rejection budget remains in force. Head invalidation
and full cache clears also discard the size preference.

Region destination reuse now preserves virtual homes defined in a loop's
preheader. A value's last use in one body is not its last use across iterations:
destructively redefining its virtual register can overwrite its invariant
spill slot or pinned register. The saved pre-change binary reproduced a
single-thread zstd crash with Tier-2 enabled; excluding these homes repairs
that workload. The discovery oracle checks the immutable-home contract and
twelve invariant/accumulator pairs under register pressure.

Five interleaved cache-on/off runs of two-million-iteration generated regions
measured median throughput gains of 4.05x (2D vector ADD), 1.96x (2S vector
ADD), 2.45x (scalar D ADD), and 2.40x (scalar S ADD), with independent final
value checks. Fixed-iteration CoreMark medians were 15.8101 s for the saved
baseline, 15.8224 s with an eight-block cap, and 15.5748 s with four blocks.
Each used one warm-up and three measured 110,000-iteration runs with all CRCs
validated. Eight blocks were approximately neutral on CoreMark; the small
four-block difference is not a general performance guarantee. These results
do not establish game FPS. See [validation](../../../../Docs/archive/TESTS-history.md#eight-block-superblocks-and-region-vector-state-2026-10-12).

## Native acquire loads and bounded trial timing (2026-10-12)

Aligned `LDARB/LDARH/LDAR W/LDAR X` now reuse the guarded native-load emitter.
The optimizer retains their original LL/SC IR operation as a memory-effect
barrier; only code generation lowers the non-exclusive load to an x86 load.
Acquire-only blocks initialize the direct-window base at cold and chain
entries. Bounds, sticky permission/userfaultfd checks, fault-site registration
and precise architectural recovery use the existing memory path. Unaligned
accesses exit to the existing interpreter implementation; forced-software
guard/no-fault-recovery configurations retain the helper implementation.
Exclusive loads/stores use the shared exclusive monitor (see "Native exclusive
loads and stores", 2026-10-20).

The mapping follows Linux's reference implementations of
[arm64 acquire loads](https://github.com/torvalds/linux/blob/v6.12/arch/arm64/include/asm/barrier.h)
and [x86 acquire ordering](https://github.com/torvalds/linux/blob/v6.12/arch/x86/include/asm/barrier.h).
This source check supports the aligned acquire mapping; it does not extend
the existing unaligned atomic contract or prove arbitrary concurrent access
patterns correct. Widths, aliases, NZCV, XZR, reservation preservation and
precise SIGSEGV/SIGBUS state have focused executable checks against QEMU.

Linear trial quotas now begin at `ceil(128 / guest_instructions)` traversals
(at least one). The existing short-baseline rule doubles the quota up to
4,096; CPU-time clocks, matched work/fingerprints/exits, eight pairs and six
wins remain required. The global linear-entry ceiling is 8,192 instead of
524,288, limiting timer calls when profiles or CPU-local slots do not produce
comparable windows. Inconclusive trials retain Tier-1. Closed-loop sampling
retains its initial 256-iteration windows.

Five alternating before/after runs of a two-million-iteration aligned acquire
loop, with Tier-2 disabled and identical guard settings, reduce median loop
time from 32.4066 ms to 2.4128 ms (13.43x). Each run validates its independent
final sum. This isolates native acquire-load overhead; it is not a CoreMark
or FPS result. See [validation and remaining gaps](../../../../Docs/archive/TESTS-history.md#native-acquire-loads-and-trial-timing-2026-10-12).

## Indirect branches and host return boundaries (2026-10-12)

With the default chain-skip frame layout, Tier-1 register-branch exits
(`BR`, `BLR`, `RET`) probe a per-host-thread indirect-branch lookup table
(IBL). Its 4,096 direct-mapped entries hold a guest PC and the cached block's
chain-skip entry. Dispatch populates entries; a cold target or hash collision
returns to dispatch. Ordinary frames (`BIFROST_NO_CHAIN_SKIP=1`) and
`BIFROST_NO_CHAIN=1` retain the previous indirect exits.

Generated probes check the JIT's dispatch generation, `jit_stop_pc`, nested
`jit_call_depth` and the execution bound (the shared 256-edge budget in ST, the preemption epoch in MT) before jumping.
Invalidation and Tier-2 publication advance the generation, revoking stale
entries. The table belongs to the host thread and is rebound at native dispatch
and helper entry, including for cloned CPUs. Timed Tier-2 trials unbind it to
keep execution inside their private sampling graph. Differential replay also
unbinds it for the measured block: unpatching static edges alone cannot prevent
a warmed indirect target from executing extra instructions or stores outside
the reference instruction count and memory snapshot.

The signal-return trampoline in `Source/System/Core/Signals.cpp` is executable
guest code (`mov x8,#139; svc #0` at `TRAMPOLINE_ADDR`), rather than a host
callback exit sentinel. `deliver_signal` installs the handler's PC and LR and
returns; the normal guest dispatcher runs it. A handler's RET may therefore
chain into a warmed trampoline. Its SVC terminates the block through an
unchainable exit, reloads the PC restored by `rt_sigreturn` and returns to
dispatch before executing that continuation. This matches Linux's
[AArch64 signal restoration](https://github.com/torvalds/linux/blob/v6.12/arch/arm64/kernel/signal.c)
and [vDSO trampoline](https://github.com/torvalds/linux/blob/v6.12/arch/arm64/kernel/vdso/sigreturn.S).
Host thunk and loader callback loops in `ThunkWiring.cpp` and `ElfLoading.cpp`
use interpreter `step()` with LR `0x1000`; the JIT SDL thread runner explicitly
sets `jit_stop_pc`. A future host runner returning to real guest code must set
that stop boundary rather than rely on the target being absent from the IBL.

`jit_mt_publication.cpp` checks warmed trampoline hits and SVC cold exits in
ST/MT, plus executable stop PCs and nested helper boundaries, in both frame
layouts. `jit_bitfield_regalloc` reproduces the verifier escape when IBL remains
bound. See [the validation record](../../../../Docs/archive/TESTS-history.md#indirect-branches-watchdogs-and-lazy-controllers-2026-10-12).

Hang detection is now an opt-in diagnostic (`BIFROST_HANG_WATCHDOG=1`): it
enables the main/worker same-PC limits, main frozen-loop detection and JIT
dispatch/call-helper limits that can stop or demote valid long-running code.
This does not disable the chain preemption bound, host call-depth limit, guest
memory checks or explicit instruction limits. `test_long_call_loop` checks
60 million calls on each of the main and worker CPUs against an inline oracle.

## Half-precision conversions and ARM NaN results (2026-10-12)

The JIT runs these through `CALL_INTERP`, so both engines shared each defect.
SpongeBob's Spine outfit repack widens half-float pixels with vector `FCVTL`;
the interpreter implemented only the single-to-double form and sent
`FCVTL .4s, .4h` (`0x0E217800`) to an unrelated handler. Fixed in the
interpreter, following Arm's FPConvert/FPRoundInt with FPCR defaults:

- `FCVTL/FCVTL2` from halves and `FCVTN/FCVTN2` to halves (Q=0 zeroes the top
  half, FCVTN2 keeps the low half). FCVTXN has no single-to-half form, so its
  sz=0 encoding raises the decode error.
- `h2f`/`d2h`/`f2h` (`FloatCommon.hpp`): exact widening including subnormals
  (they had been half their value), one round-to-nearest-even step for
  narrowing (they truncated, and double inputs rounded twice), overflow to
  infinity, and quieted NaNs keeping their payload (NaN had become infinity).
  `FPCR.DN` selects the default NaN; `FPCR.RMode`, `FPCR.AHP` and FPSR flags
  are not modeled.
- Scalar `FCVT Sd, Hn` and `FCVT Dd, Hn` were matched with unallocated
  encodings (`0x1E634000`, `0x1E224000`); the real `0x1EE24000`/`0x1EE2C000`
  ran as no-ops. Unknown scalar FP encodings now raise the decode error
  instead of the former `[FP-NOP]` log-and-skip.
- Vector `FRINT*` quiets signalling NaNs (host libm returned them unchanged);
  scalar `FADDP/FMAXP/FMINP` use `arm_fp_binop`, so invalid sums give +qNaN
  and NaN operands propagate in ARM order instead of x86's.

The instructions came from a fallback profile diffed across one equip.
`BIFROST_FALLBACK_PROFILE` now expands `%p` to the host PID: an Android app's
game, WebView and service processes otherwise overwrite one file. A throwaway
fixture covering every interpreted instruction in that window (FP min/max,
pairwise, rounding, conversions, widening adds, byte atomics, CASAH) then
matched QEMU 11.1 bit for bit in both engines. References: Arm
[FCVTL](https://www.scs.stanford.edu/~zyedidia/arm64/fcvtl_advsimd.html),
[FCVTN](https://www.scs.stanford.edu/~zyedidia/arm64/fcvtn_advsimd.html) and
[FCVT](https://www.scs.stanford.edu/~zyedidia/arm64/fcvt_float.html).

### Reciprocal estimates and refinement (SpongeBob, 2026-10-07)

The installed Unity library's first missing reciprocal step was
`libunity.so+0x4f6414`, `frecps v3.4s,v16.4s,v18.4s` (`0x4e32fe03`).
Disassembly identifies the complete sequence: FRECPE, FRECPS, FMUL,
FRECPS, FMUL. The RX mapping starts at ELF vaddr `0x4df000`, explaining
the crash report's anonymous-mapping-relative offset `0x17414`.
Unity contains 1,114 FRECPE, 3,607 FRECPS, 401 FRSQRTE and 1,125 FRSQRTS
instructions, in `.2s` and `.4s` forms. Static presence is not execution proof.

All four operations now share scalar S/D and vector `.2s`/`.4s`/`.2d`
interpreter semantics. JIT and Tier-2 use CALL_INTERP for this family.
The shared decoder predicate precedes scalar integer conversions: their
old mask discarded bit16 and misclassified scalar FRECPE/FRSQRTE as
SCVTF/UCVTF. Half-precision arithmetic and reserved Q=0,D forms trap;
FEAT_FP16, AFP and RPRES are not advertised.

FRECPS computes fused `2-a*b`; FRSQRTS computes fused `(3-a*b)/2`.
FRSQRTS halves an exactly scalable operand before FMA, preventing
intermediate overflow and a second rounding. Two tiny odd significands
use the directed-rounding result around 1.5. Source registers are
snapshotted before destination writes; scalar and Q=0 unused bits clear.
Infinity times zero returns 2 or 1.5 without invalid. NaN processing
negates the first operand's sign before selecting/quieting its payload.

FRECPE/FRSQRTE use Arm's specified eight-bit estimate, replacing full host
division/sqrt. FPCR rounding, default-NaN and flush-to-zero controls are
honored, and cumulative exceptions update FPSR while preserving the host
floating-point environment. Enabled synchronous FP exception traps remain
outside the emulator's existing FP exception model.

The contracts were checked against Arm's
[FRECPS](https://www.scs.stanford.edu/~zyedidia/arm64/frecps_advsimd.html),
[FRSQRTS](https://www.scs.stanford.edu/~zyedidia/arm64/frsqrts_advsimd.html),
[FRECPE](https://www.scs.stanford.edu/~zyedidia/arm64/frecpe_advsimd.html),
[FRSQRTE](https://www.scs.stanford.edu/~zyedidia/arm64/frsqrte_advsimd.html)
and their linked shared pseudocode. QEMU's
[fused-step helpers](https://github.com/qemu/qemu/blob/master/target/arm/tcg/helper-a64.c)
and [estimate helpers](https://github.com/qemu/qemu/blob/master/target/arm/tcg/vfp_helper.c)
provided an independent implementation comparison. `jit_simd_recip` checks
45 assertions, including result/FPSR corpus hashes from QEMU cortex-a53.

### SIMD logical fallback and Unity UI colors (2026-10-08)

The SSE2 memory path for `SIMD_LOGICAL` inverts its second operand with
`pcmpeqd xmm2,xmm2; pxor xmm1,xmm2`, then applies PAND, POR or PXOR for
BIC, ORN or EON. Use the register encoding helpers: the former literal
ModRM bytes `E2`/`E1` addressed XMM4 instead of the documented scratch
registers. Legacy PANDN computes `~destination & source`, so an all-ones
destination cannot be used to invert its source. The VEX cache path uses
VPANDN with the second Arm operand as its first source for BIC.
These operand rules were checked against Intel's
[instruction reference, PANDN](https://cdrdv2-public.intel.com/789581/325383-sdm-vol-2abcd.pdf).

In the installed SpongeBob Unity library, the first wrong instruction in
the color packer at `libunity.so+0x4f4ab8` was the BIC at `+0x4f4ac8`.
Opaque white packed to `00000000` under JIT, versus `ffffffff` under the
interpreter and QEMU. UI meshes were submitted with zero vertex colors,
making the age dialog and ocean background invisible while bubbles rendered.
`Tests/Unit/jit_simd.c` reproduces that exact instruction sequence, checks six
packed colors including clamping, and checks 256 BIC/ORN cases across
both Q widths, destination aliases and equal operands. Run it with
`BIFROST_NO_VEC_CACHE=1` to force the repaired SSE2 fallback. These tests
do not directly exercise the EON IR suboperation.

The rebuilt game displayed the age dialog and ocean background without
the diagnostic color override, then advanced to its loading screen.
The real-GPU run presented 2,195 frames over 204 seconds, including
120 seconds after the age dialog appeared, with no reported guest failure.
Gameplay beyond the loading screen was not verified.

## Optimization checkpoint (2026-10-11)

Three matched 60,000-iteration CoreMark runs per binary measured median
throughput of 2,689.86 iterations/s before the flag/guard changes and
4,278.69 iterations/s after them: about 59.1% higher throughput. All runs
exceeded ten seconds and passed the seed, list, matrix, state and final CRC
checks. That comparison predates SSA and does not measure its benefit.
A separate same-binary Tier-1 SSA on/off comparison measured medians of
4,360.15 and 4,382.44 iterations/s respectively (about 0.5% lower with SSA).
Treat SSA's result as approximately neutral here. Unshared constants and
first-use input placement then turned SSA's CoreMark code-size change from
+207 bytes (243 blocks larger, 213 smaller) into -3,155 bytes (20 larger,
211 smaller), but medians stayed at 4,377.01 (SSA) and 4,397.22 (legacy)
iterations/s: code size was not the cause of the remaining difference. Neither comparison
remeasures the emulator's percentage of native CPU performance or establishes
a Tier-2 SSA speedup.

The differential gate passed 74 fixtures and six threaded oracle runs.
The SSA host oracle passed 21,574 assertions. After the final Tier-2 backedge
state fix, discovery, feedback and timing oracles passed all twelve combinations
of single/multithread execution and ordinary/chain-skip layout. Focused flags,
scalar guard and userfaultfd checks also passed with interpreter/reference
comparisons and forced software guards. These are bounded correctness tests,
not proof that arbitrary games are stable.

A bounded real-GPU voxel-game run continued presenting for roughly 90 seconds
without a reported guest failure; its swap-call count is not a gameplay FPS
benchmark. The user reported a noticeable improvement in dhewm3, followed by
intermittent freezes. The freezes remain unresolved: no failing PC, wait state
or controlled SSA on/off reproduction has been captured. See
[the Doom 3 status](../../../../Docs/Apps/doom3.md). Do not describe this checkpoint as a freeze fix.

## Native-code reduction checkpoint (2026-10-11, later)

CoreMark was 100% generated code under `BIFROST_PROF=1` (no dispatch,
translation or interpreter samples), so this pass removed host instructions
from hot blocks rather than dispatcher work. A four-instruction list-walk
block had been about 70 host instructions on its fast path.

- **Flag commit:** `emit_materialize_flags` is `lahf; seto al; and eax,
  0xC101; imul edx, eax, (1<<16)|(1<<21)|(1<<28); and edx, 0xF0000000`,
  plus one XOR for SUB's inverted C and the from_sub bit. Each of NZCV
  receives exactly one shifted copy and no lower copy can carry into
  them. RAX is saved around it; no PUSHFQ.
- **Flag load:** `emit_load_flags_from_pstate` builds the SAHF image, sets
  OF with `add al, 0x7F` (AL = V) and returns SUB convention directly,
  replacing its POPFQ and the separate CF-normalize helper (another
  PUSHFQ/POPFQ pair).
- **Guard flag:** the sticky software-check flag lives at
  `window_base - 8` in a readable header page before the guest
  reservation, so every native load/store tests it with one
  `cmp byte [r10-8], 0` instead of `movabs`, `movzx` and `test`.
- **Chain-skip by default:** chain edges skip the frame teardown and
  prologue. Enabling it exposed a latent bug in both layouts: a mid-block
  CALL_INTERP whose step changed the PC (SIGILL delivery) left through the
  chain slot, which ran the static successor instead of the handler. That
  exit now returns to the dispatcher (`jit_interp_exit`).

Same-binary CoreMark (auto-calibrated, it/s): 4,365 before; ~4,400 with the
guard flag; ~5,080 after the flag commit; ~5,420 after the flag load;
~7,400–7,550 with chain-skip on. QEMU 11.1 TCG measured 7,699 on the same
binary. The benchmark runner's fixed-iteration run (110,000) takes ~15.2 s.
The `bench_*` microbenchmarks moved within run-to-run noise except `sort`
(~8% faster) and `memcpy` (~0.78 s → ~0.59 s). The full suite (311),
`--no-chain-skip` and `--no-jit` quick suites, `make verify` and the Tier-2/MT
scripts pass. Games were not run in this pass, so application FPS is unmeasured.

### Inline native SIMD kinds (2026-10-13)

`SIMD_NATIVE_EXTRA` codegen first tries `emit_native_simd_inline`
(`CodeGen/Native/NativeSIMDInline.cpp`) and calls `run<K>` only when it
declines. A helper call flushes every cached GPR, pushes `WIN_REG` and
counts as a call for Tier-2. In a SpongeBob steady-state profile, helper
bodies alone were 3.5% of sampled CPU. The inline kinds and their x86 forms:

- **EXT:** `psrldq`/`pslldq`/`por`. Q=0 packs Vn.8B and Vm.8B into one
  register first.
- **FCMEQ/FCMGE/FCMGT and the #0 forms:** `cmpps`/`cmppd` with ordered
  predicates (EQ_OQ, LT_OS, LE_OS), so NaN lanes compare false as on ARM.
  GE/GT swap operands. Generated code never sets MXCSR DAZ/FTZ, so
  denormal inputs compare as in the helper; FPCR.FZ is unmodelled in both.
- **CMEQ #0:** `pcmpeq{b,w,d}`. `.2d` uses `pcmpeqd`, a dword swap and
  `pand`, so it needs only SSE2.
- **REV64:** `pshufd`, or `pshuflw`/`pshufhw` plus a byte swap within words.
- **Vector FMOV (immediate):** the expanded constant via `emit_mask`
  (RAX only).
- **USHL/SSHL with 32- or 64-bit lanes:** needs AVX2 (`vpsllv`/`vpsrlv`).
  The count is Vm's low byte zero-extended, so a negative shift is
  >= 128 and shifts left to 0. The right count, `-b & 255`, is >= 129 for a
  positive shift. USHL is `left | right`. SSHL's right shift is
  `srl(n ^ sign, c) ^ sign`, which gives the sign for large counts, and it
  is selected only in lanes whose count byte is negative. 8/16-bit lanes and
  hosts without AVX2 keep the helper.
- **BSL/BIT/BIF:** `base ^ ((base ^ other) & mask)` with `pxor`/`pand`, after
  loading Vn, Vm and Vd.
- **DUP (element):** `pshufd` for 32/64-bit lanes; 8/16-bit lanes shift the
  lane to byte 0 (`psrldq`, `punpcklbw` for bytes), then `pshuflw`/`pshufd`.
- **ADDV:** shift-and-add halving with `psrldq` and `padd{b,w,d}` (Q=0
  clears the upper half first), then a byte-shift mask keeps lane 0.
- **MLA:** `pmullw` (16-bit), `pmulld` (32-bit, SSE4.1) or, for bytes, the
  low bytes of word products of the even and of the shifted odd bytes; then
  `padd` with Vd. MLS is not in this row.
- **FRINTN/M/P/Z:** SSE4.1 `roundps`/`roundpd` modes 0-3. A NaN lane takes
  the interpreter step (payloads, FPCR.DN). FRINTA/I/X keep the helper.

Every source is loaded before Vd is written, so aliased registers behave as
in the helper. Both caches already refuse blocks containing this op, so
`cpu.v_lo/v_hi` are current and XMM0-5 are scratch.
`native_simd_inlinable` is exact for the emitter, and
`plan_tier2_region` counts only helper-called words as calls.
`jit_native_simd_gen` runs the inline bodies against the QEMU hashes, and
mutating an inline predicate fails it. `jit_native_simd_inline` adds
every USHL/SSHL count byte and aliased Vd. A synthetic guest loop of EXT,
FCMGT, REV64, USHL, FMOV and ADD fell from 1,682 to 104 ms of CPU. That is
an upper bound for this op mix, not a game measurement.
`Scripts/Testing/simd_coverage.py` sweeps the whole FP/SIMD
data-processing group (2^19 words, Rd/Rn pinned) under QEMU and Bifrost in
about 20 seconds. It reports instructions Bifrost is missing, unallocated
encodings it accepts, differing results, and interpreted encodings, grouped
by mnemonic. Its first full run found a host SIGFPE: reserved DUP (element)
and INS (general) encodings divided by a zero element size in the
interpreter, crashing both engines.

Baseline after the [2026-10-13 fixes](#base-armv80-fpsimd-sweep-fixes-2026-10-13)
(the 2026-10-12 baseline had 23,806 missing, 38,403 accepted and 12,448
differing words):
- **Valid words:** 77,672 of 524,288 under QEMU.
- **Missing:** 25,651 words, none of them base ARMv8.0. All belong to
  features Bifrost does not advertise in AT_HWCAP (FP16, dot products,
  SHA3/SM3/SM4, RDM, FCMA, FHM, BF16, I8MM); FP16 scalar FP now traps.
- **Accepted unallocated:** 2,315 words: reserved sizes in two-register
  misc, permutes and FP by element.
- **Differing results:** 57 words, all FP16 or other unadvertised forms
  (for example FP16 fixed-point `scvtf h, h, #imm`, which should trap).
- **Interpreted:** 22,839 words: the NaN cold steps described above, the
  by-element saturating multiplies and other CALL_INTERP forms.
The sweep compares v2, x2 and NZCV only; FPSR is not part of its hash.

Across-lane reductions, widening three-different ops and
pairwise long adds are covered by `jit_simd_widen_reduce`. FP lane helpers
(FMAXP/FMINP/FMAXNMP/FMINNMP, FCMxx #0, all seven vector FRINT modes, and
half-precision FCVTL/FCVTN) call the shared `FloatCommon.hpp` semantics
(`arm_fp_binop`, `arm_frint`, `h2f`/`f2h`) that the interpreter uses.
`jit_simd_fp_lanes` checks them, together with scalar and vector FP
arithmetic under FPCR.DN, against per-encoding hashes generated by QEMU.

Byte shift-by-immediate (all nine SHL…SRSRA forms) has no SSE2 byte shift.
`emit_lane_shift` builds it from word shifts on the low and high bytes of
each word, using XMM1 (XMM2 when shifting XMM1) as the temp. Word counts
of 16 give 0 or the sign fill, which is the ARM full-byte result. Byte
forms stay on the SSE2 path even on AVX2 hosts.

`SIMD_NATIVE_STRUCT` terminates Tier-1 execution with the helper's dynamic
next PC, so a memory fault returns to the guest signal handler rather than
continuing through a static fall-through edge. Do not chain or fuse this
boundary into Tier-2 regions. Validate the full footprint before changing
vector registers or the post-index base, and snapshot aliased sources.

SDL thread callbacks set `CPU::jit_stop_pc` to their return sentinel. Nested
`jit_call_helper` dispatch must stop there, and generated call continuations
must unwind without reloading or writing stale cached caller state. Keep
this host boundary out of architectural CPU copies and retain the interpreter
runner for `--no-jit`. `test_sdl_thread` includes nonlocal return coverage.

Native BL/BLR execution retains at most 16 nested guest-call frames on the
host stack (`CPU::JIT_MAX_CALL_DEPTH`). Before another native call, commit
guest registers, vectors, LR and target PC, then request dispatcher execution
and unwind the existing native callers. Every direct-call continuation and
`jit_call_helper` must propagate that request without executing the caller's
guest continuation or restoring stale cached state. The outer dispatcher
clears the request once the depth reaches zero and resumes at the committed
target. This limits host stack use independently of guest recursion depth;
it does not change or enlarge the guest stack. The depth and request are
host-only fields, excluded from architectural CPU copies.

`jit_call_helpers 20000 deep` checks both recursive BL and indirect BLR
returns against their arithmetic result; the old unbounded implementation
overflowed the host stack on this fixture. Also run it with
`BIFROST_NO_DIRECT_CALL=1` to cover helper dispatch. These checks cover deep
calls, not arbitrary embedding stack sizes or concurrent mapping changes.

Separate known memory limitation: `Memory::read_access` and `Memory::write`
validate permissions before copying through the host reservation without
holding the mapping lock across the copy. Concurrent `mprotect`/unmap can
invalidate that range between the check and `memcpy`; a repeated protection
toggle against slow stores reproduces a host SIGSEGV. Registered native JIT
fault recovery does not cover those C++ copies. The call-depth fix does not
repair this race, and it was not the faulting operation in the captured
host-stack overflow.

Build the SDL/GL configuration, then run `bash Scripts/Testing/test_native_doom_gaps.sh`
for every retained Doom capture gap (625 encodings, 20,000 randomized cases).
`Tests/Unit/jit_doom_gap.elf` contains fixed QEMU-checked oracle cases and is also
registered in `Scripts/Testing/run_tests.sh`. A zero explicit IR fallback count alone
is insufficient: check actual generated execution and host capability gates.

## Dispatch cache and worker profiling (2026-10-04)

### Interpreter recovery reasons (2026-10-16)

`BIFROST_FALLBACK_PROFILE=/tmp/fallback-%p.tsv` retains the original six
inventory columns and appends `reason`: `general` for ordinary interpreter
entry and `fp-special` for a generated FP special-value recovery step.
The key includes the reason, so the same PC can have separate rows. The
classification describes the entry path: `fp-special` does not mean every
input was a NaN, and `general` does not by itself establish missing native
instruction support. The FP guards and interpreter semantics are unchanged.

The reason is scoped to one step and restored on nested calls and exceptions;
it is thread-local. No per-step scope is installed when inventory collection
is disabled. `jit_fp_interp_step` also gives native stack profilers a separate
entry from `jit_interp_step`. Use inventories with a sampling profile and
action markers; counts alone do not measure the duration or cause of a hitch.

The thread-local dispatch cache uses up to 8,192 two-way sets (16,384
entries, 512 KiB per dispatching thread). It starts at 256 sets and grows
fourfold after one eviction per set (see the 2026-10-24 section). It is
allocated on a thread's first dispatch and freed at thread exit (pthread key),
so host threads that never run guest code carry none of it. With the previous 1,024 sets, SpongeBob
gameplay sent 32% of dispatches (7.9M per 15 s, nearly all evictions) to the
900k-entry shared table, whose bucket walk and lock made `run_block` about
10% of sampled CPU; the larger cache's in-game effect is not yet measured.
Way 0 is most recently used; second-way hits move their target to the front.
Both native functions and null interpreter-fallback decisions are cached.
Owner/invalidation-generation checks revoke both ways before reuse. Tier-2
promotion and explicit invalidation use the same insertion/erasure helpers.

In shared multithread mode, existing call targets can be read under the
shared block-table lock. Compilation still rechecks under the exclusive lock.
That checkpoint preceded the MT publication implementation below. Code
reclamation remains deferred.
Range invalidation advances the dispatch generation only when a cached block
or an inlined guest-code range overlaps; data-only mapping changes retain
valid dispatch entries. Code bytes remain unrecycled during execution.

`BIFROST_JIT_DISPATCH_STATS=1` enables optional per-thread hit/eviction counters.
With `--verbose`, the code-cache summary includes `last`, `way0`, `way1`,
`table`, `evictions`, set count and associativity. Counters are batch-flushed
instead of atomically updated on every hit; worker snapshots can omit pending
counts. Owner changes discard pending diagnostic counts rather than assigning
them to another JIT. Counting is disabled by default.

`BIFROST_PROF=1` registers the stable reserved code-buffer range independently
on each host thread and JIT owner. Process signal/timer installation happens
once, and nested dispatch/translation guards restore their previous state.
The registered range covers later logical cache growth. The dispatch bucket
still includes native helpers called inside dispatch, and the sampled-PC
histogram remains local to the thread that reports it; this is not complete
helper/contention attribution.

`BIFROST_PERF_MAP=1` appends each published Tier-1 block to
`/tmp/perf-<pid>.map` (perf's JIT symbol-file format) as
`aarch64:<guest pc> @<host window address>`. The size runs to the emission
end at publication; Tier-2 regions are not listed, and a reused address after
a cache flush is named by its latest line. `perf record -p <pid>` then names
generated code, and the host-window address resolves through
`/proc/<pid>/maps` to the guest library and file offset. The file is not
removed at exit.

A [native Doom 3 capture](../../../../Docs/archive/apps/doom3-history.md#native-dispatch-profile-2026-10-12)
on October 12 resolves this distinction: native stacks in `jit_ldxr` account
for 11.1% of sampled user CPU, and Tier-2 trial timing for 6.57%, while
`run_block` itself accounts for 2.09% leaf time. The broad SIGPROF dispatch
percentage therefore must not be treated as pure block-lookup overhead.
These are loaded-save profile observations, not an FPS comparison; kernel
time and generated descendants are excluded from the native stack shares.

`Tests/Unit/jit_dispatch_cache.c` checks indirect calls on three guest threads,
synchronized executable-code replacement and data mmap/munmap churn against
an arithmetic oracle. `bash Scripts/Testing/test_jit_profiler.sh` deterministically
checks the sampler's actual range predicate for multiple host threads and
JIT owners, including addresses beyond the initial logical cache capacity.

## Guest-call helper overhead (2026-10-04)

Nested `jit_call_helper` returns no longer flush shared atomic counters on
every tiny call. A per-thread nesting guard publishes the remaining tail
when the outermost helper exits; long-running callees retain the existing
64K-block batch flush. The guard restores nesting on C++ exception unwind.
SDL callback/guest nonlocal-return checks retain their sentinel handling.

BL/BLR helper wrappers materialize guest NZCV before the call, invalidate
host flag tracking, and treat the callee's CPU state as authoritative. They
now use `emit_call_aligned(..., preserve_flags=false)`, avoiding redundant
PUSHFQ/POPFQ and their stack padding. Other native helpers retain flag
preservation by default. Call alignment, WIN_REG preservation, vector
writeback/reload and stop guards are unchanged. The ordinary BL helper path
also omits the duplicate copy of the helper's returned PC into CPU state,
matching the existing BLR path.

`jit_call_helpers` checks nested arithmetic and callee-written Z/C flags
across three guest threads. Optional `1000 single` arguments allow a clean
register/memory verification run with `BIFROST_NO_DIRECT_CALL=1` so the helper
wrapper is exercised even in a single-threaded process. The gate runs that mode for differential checks and separately runs the
original three-thread workload against its arithmetic/NZCV oracle. Concurrent
replay is suspended rather than restoring shared memory underneath workers.

## 2026-11-28 — IBS on Solar Smash, and what the hot block contains

First profile with AMD IBS (`perf record -a -e ibs_op/cnt_ctl=0/ -c 100000`) instead of the
in-process 100 Hz sampler, so the reported instruction is the one that retired and JIT code
is not skipped as "unknown". `perf_event_paranoid` was -1 and `kernel.yama.ptrace_scope` 1
for these runs. Blocks were resolved by joining samples to `/tmp/perf-<pid>.map`
(`BIFROST_PERF_MAP=1`, written by `CodeCache.cpp`) with a script in `/tmp`; perf itself
does not read that map.

Run: 45 s of gameplay, pid 702913, 85,265 samples.

| where | share of the process |
|---|---|
| JIT blocks we generate | 49.4% |
| `[unknown]` (thunked host libs) | 15.5% |
| bifrost-emu (C++) | 10.6% |
| kernel | 10.5% |

Named host symbols: `FrostJIT::run_block` 2.07%, `Memory::mremap_dontunmap` 1.17%,
`translate_block` 0.64%, `lock_table_shared` 0.57%, `optimize_ir` 0.48%, `bind_ibl` 0.32%.
About 2% is compilation, not execution.

The guest side is flat: no block above 0.70%. The tightest cluster is three blocks 0xE0 apart
(`0x70086744ec`, `0x700867454c`, `0x70086745cc`) at 1.71% of the process together.

BIFROST_CODE_DUMP was added for this (perf cannot read the code back: `/proc/<pid>/mem` needs
root or ptrace). A 90 s run with `BIFROST_CODE_DUMP=large` wrote 844 blocks. 94 blocks of 200
instructions or more: the share of instructions that touch the CPU struct is 6% at the low end,
13% at the median, 41% at the top.

The block of 9,113 bytes — the size IBS ranked hottest, 2,404 host instructions — is 576
`movups` of guest vector registers to and from the CPU struct: **24% of the whole block**.
Integer guest-register traffic is 81 instructions, helper calls 26, own-stack references 52.
The reloads come in bursts: eleven `movups 0x1xx(%rbx),%xmmN` in a row at block entry, and
vectors that were never modified are written back too.

So the fat is vector register materialisation at block boundaries, not integer spilling. The
guest pc is not stable across runs (the guest library base is randomised), so blocks are
identified by size and by the size match against a profiled run.

### CoreMark on the same day

`Tests/Unit/coremark.elf`, recorded the same way (IBS period 20000 over one full run):
20,123 iterations/s, 98.3% of 506,027 samples inside JIT blocks, and 87% of the run in three
guest pages (`0x401000` 37.5%, `0x402000` 31.4%, `0x400000` 18.4%). The hottest block
(`0x401f84`, 8.15%) is 378 bytes and 92 host instructions: 31 of them (34%) touch the CPU
struct, 2 are helper calls, none are float. Its prologue is nine instructions (six `push`,
`mov %rsp,%rbp`, `sub $0x8000,%rsp`) and the block never references that frame.

Two claims were checked against the emitter before acting on them, and both were wrong. The
`0x8000` frame is the chain-skip arena (`X86Emitter.cpp`, allocator comment), not waste, and
blocks that chain do reference it (52 references in the game's hot block). The vector cache
already allocates slots by next use with dirty tracking (`VectorCache.cpp`), so the game's
`movups` are boundary synchronisation, not a missing lazy path. `BIFROST_LEAN_SSA` on CoreMark
is inside noise: 20,371 and 20,392 without it, 20,555 and 20,115 with it.

### The per-operation split, game against CoreMark

`BIFROST_PROF=1 BIFROST_STATS_PERIOD=5`. The report prints to stderr, which under Asgard is the
app's logd socket; `asgard logs` truncates it, but the full session is
`$XDG_DATA_HOME/bifrost/android/<pkg>/managed/last-run.log`, and that is where these lines come
from.

| body time by operation | CoreMark | Solar Smash |
|---|---|---|
| guest state moves | 22.3% | 30.4–31.7% |
| memory (with guards) | 26.0% | 31.2–31.7% |
| integer ALU | 22.0% | 19.3–22.0% |
| flag setting | 11.3% | 1.4–1.5% |
| branches | 17.4% | 7.5–7.9% |
| FP and SIMD | 0% | 6.1–9.0% |
| helper calls | 0% | 0.2% |
| in code with spills or reloads | **0.9%** | **15.2%** |

Sections: CoreMark entry 10.4% / body 84.6% / exit 3.5%; Solar Smash entry 18.1% / body 64.0% /
exit 9.6% / shared stubs 6.3%, over 2,963 samples on 149 threads (65 lost).

So the allocator is not under pressure in CoreMark (0.9%) and is in the game (15.2%), and block
entry costs 18.1% in the game against 10.4% in CoreMark. Any claim that spills do not matter,
made from CoreMark, is wrong for the game.

## CoreMark on frost-run in several threads (2026-12-29)

The table in the README, for FrostJIT 1.5.4. CoreMark from EEMBC's repository (96a71e4743), `-O2 -DPERFORMANCE_RUN=1 -DUSE_PTHREAD -DMULTITHREAD=N`, static, seeds
`0 0 0x66`: native with gcc 16.2.1, the ARM64 objects with `aarch64-linux-gnu-gcc` 16.2.0 against musl's headers, linked with the musl toolchain. Ryzen 7
5800X3D, governor and energy preference on `performance`; one thread pinned to CPU 3, more threads not pinned. Three rounds, taking turns, each run 12 to 17
seconds, all validated. The desktop was in use: other programs took 1.1 to 1.7 CPUs.

| Threads | Native | FrostJIT | With `BIFROST_REGIONS=1` | QEMU 11.2.0 |
|---|---|---|---|---|
| 1 | 37,703 / 38,026 / 38,261 | 20,579 / 20,618 / 20,818 | 21,485 / 21,666 / 21,698 | 9,264 / 9,286 / 9,329 |
| 4 | 149,340 / 150,477 / 150,716 | 77,610 / 82,163 / 83,333 | 83,193 / 83,635 / 84,156 | 37,330 / 37,356 / 37,371 |
| 8 | 282,232 / 285,066 / 288,052 | 150,169 / 151,903 / 152,553 | 120,774 / 153,893 / 154,897 | 67,756 / 68,232 / 68,683 |
| 16 | 353,735 / 364,217 / 364,305 | 166,667 / 167,858 / 169,157 | 167,824 / 171,446 / 174,340 | 73,139 / 73,384 / 73,400 |

The 120,774 was most likely [a block stuck in its first translation](#a-late-count-kept-a-block-in-its-first-translation-2027-01-01), found later. A fourth round of 8 threads gave 283,140, 140,130, 152,159 and 66,111. Don't read a gain
over 1.3.0 into it: that table used another build of CoreMark, and the versions were not run in turns.
