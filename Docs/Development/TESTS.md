# Tests

How the suite is organized and run. Passing fixtures do not establish untested application behavior, and a smoke
launch is not game playability. The dated checkpoints that used to live here (what was run, when, and what it found)
are kept unchanged in [the test history](../archive/TESTS-history.md); the changelog records what changed.

## Historical suite results

On 2026-11-01, with every fixture provisioned, the strict suite passed **377/377** under the JIT and **362/362** under the interpreter
(15 JIT-only tests are not run there), and `make verify` passed 100 differential fixtures plus ten threaded oracle runs. Missing
fixtures fail strict mode; environment skips (exit 77) stay visible. This is a dated figure, not a claim about the current tree.

## Android app smoke runs

`Scripts/Testing/android_app_smoke.py` tries ten free Android apps from F-Droid, one after another, and says where each
one first stops. It is not part of the test suite. **It opens real windows**, so run it when you aren't using the desktop,
and leave the windows alone while it runs: a click changes what the logs show.

```sh
python3 Scripts/Testing/android_app_smoke.py                    # all ten, 60 seconds each
python3 Scripts/Testing/android_app_smoke.py --only newpipe     # one of them
python3 Scripts/Testing/android_app_smoke.py --debug fault      # with more trace channels
python3 Scripts/Testing/android_app_smoke.py --fetch-only       # download without starting anything
python3 Scripts/Testing/android_app_smoke.py --judge RUN        # read a finished run's logs again
```

It needs a provisioned Android setup (`make android-provision`). Downloads, installed apps and results go under
`build/android-smoke/`; each app is removed again unless you pass `--keep`. The apps and their SHA-256 hashes are pinned in
`Scripts/Testing/android_smoke_apps.json`. They run without your Google account, with the desktop clipboard turned off and,
where systemd allows it, under memory, swap and task limits. That is not a sandbox ([security](../Project/SECURITY.md)).

| Verdict | What the logs showed |
|---|---|
| `presents` | Frames reached the window. It doesn't say the app works. |
| `one-colour` | Every sampled frame was the same single colour. |
| `no-frames`, `no-activity` | Still alive at the time limit, but nothing drawn, or no screen resumed. |
| `main-stall` | The app's main thread was still stuck at the end. |
| `java-crash`, `native-crash`, `ended-early` | It crashed or exited before the time limit. |
| `install-failed` | It wouldn't install. |

The report also lists the system calls Bifrost didn't support and the requests to other apps that nothing answered.

## Test inventory

Original regression sources ship under Bifrost's 0BSD license. Generated guest
ELFs are rebuilt locally; included and downloaded third-party fixtures keep
their upstream licenses. See [fixture distribution](../Project/THIRD_PARTY.md) for the
source/binary distinction and game-data boundaries.

The `fcsel_high_regs` regression has 61 checks for high FCSEL source registers,
FP destination 31, single/double precision, aliasing, GPR preservation, and
discarded FP-to-GPR writes to XZR. It passes under QEMU, JIT, and interpreter;
see [the vkQuake reproduction](../Apps/vkquake.md).

The runner's categories are: unit (focused guest instruction and JIT regressions and host gates), integration (guest programs in `Tests/Apps/` and
`Tests/Asm/`), sandbox, per-thread JIT, uncached FP registers (the by-element FP fixtures with `BIFROST_NO_VEC_CACHE=1` and
`BIFROST_NO_FP_CACHE=1`), interactive (scripted stdin), toybox, real-world static and dynamic programs,
dynamic linking (musl/glibc and XWayland; needs a rootfs) and benchmarks (omitted by `--quick`). The runner prints
each category's count when it starts, and `--filter REGEX` runs only the tests whose names match. Without a configured rootfs the
dynamic runs are not selected; missing guest fixtures and unavailable display or SDL support appear as skips, never as passes.

The [zstd regression](zstd.md) runs under `--filter zstd_compression` in the JIT suite.
Its host harness checks both engines, so the interpreter-only suite skips it.

`--filter '^native_simd_gen$'` checks the generated SIMD encodings against QEMU results
with FPCR.DN both clear and set. The runner allows 90 seconds for the full set so
the interpreter can finish on slower hosts.

The full `run_tests.sh --strict` run for 2.9.0 on 2027-01-01 (`a4c76d40`, an SDL/GL build on a desktop) selected 511 tests with the JIT and 449 with `--no-jit`, which leaves
out the JIT-only ones. All passed. Changes after that commit ran only their own tests. `rw_busybox_df` can fail on a desktop: `df` exits 1 when a mount denies access, as
Docker's `/run/docker/netns` does.

Three things about the setup make tests fail that are fine:

- Started as `./bifrost-emu`, which is the default, the host tests that link `libbifrost.a` (`jit_mt_publication`, `jit_profiler`, `memory_high_gap`,
  `memory_allocation_room` and others) first build the headless library inside their own time limit. After a version change that is the whole library. Run with
  `--emu build/release-sdl1-gl1/bifrost-emu`, or build it first (`make USE_SDL2=0 USE_THUNK_GL=0 lib`).
- `rw_busybox_mktemp` expects a file in `/tmp`, so it fails with `TMPDIR` set.
- `test_android_package.py` builds an Android root for most of its managed tests, and all of them stay until it ends. It ran out of space with
  15 GB free (`No space left on device`): run it in parts with `-k NAME`.

The categories (`--unit`, `--integration`, ...) can run at the same time, but not one category in both modes: some tests build their fixture in the tree.

### Base vector forms against QEMU

`External/frostjit/Tests/Unit/jit_simd_base_forms.c` (`run_tests.sh` entry `simd_base_forms`) runs one instruction word per form over boundary inputs and compares
the result and FPSR.QC with a table from QEMU: shifts, narrowing, conversions, saturating and by-element math, AES and table lookups. UMOV and SMOV are checked against C.
A new vector instruction goes in its `FORMS` list; `jit_simd_base_forms gen` prints the table under QEMU.

### Saturating narrowing shifts (2026-11-23)

`External/frostjit/Tests/Unit/jit_shrn_sat.c` (`run_tests.sh` entry `jit_shrn_sat`) builds the instruction word for every one of SQSHRN, UQSHRN,
SQRSHRN, UQRSHRN, SQSHRUN and SQRSHRUN at every shift for 16-, 32- and 64-bit source lanes, in both destination halves and with
`Vd == Vn`, runs each on lanes at the rounding, saturation and sign boundaries plus pseudo-random ones, and compares the
result and FPSR.QC with an exact `__int128` model (32,257 checks); a last loop keeps the source in a vector register. The
model and the encodings pass under QEMU, the interpreter and both JITs, and the fixture fails on a JIT without the QC update
or without the rounding add. It does not run a host without SSE4.1.

### In-place pin updates (2026-11-23)

`External/frostjit/Tests/Unit/jit_pin_inplace.c` (`run_tests.sh` entry `jit_pin_inplace`) runs self-loops that update pinned registers in the
shapes the optimisation takes: a counter in `x0` with a later reader of the new value, 64-bit add/sub/eor/orr, 32-bit
add/sub/eor/mul, the old value read before the update, a `madd`, each checked against plain C for several trip counts, and a
faulting load on either side of the update (the registers in the signal frame must show the update done or not). It passes
under the interpreter and the JIT, with and without `BIFROST_NO_PIN_INPLACE`, and it fails (7 `madd_shape` checks) with the
`ADD` guard in `Arithmetic.cpp` removed. Since 2026-11-25 it also covers pins read without a copy (an old value read after the register is
rewritten, operands equal to the result, a shift count, `subs` into x0) and results written straight into a pin (every load width, a list walk
`ldr x0, [x0]`, two written-first registers, each faulting at several iterations); it fails with the write check of `scan_pin_reads`, the shift
count rule, the x0 rule or `finish_pin_dest` removed. `run_tests.sh` also runs it with `BIFROST_JIT_SOFTWARE_GUARD=1`
(`jit_pin_inplace_software_guard`), where the guarded load declines; its `sext_pins` checks fail there if a load path ignores `sext_load_`.
It also reverses empty and populated lists to check two pin copies whose source registers
are rewritten before the final store. It does not run threads or a game.

### Six pinned registers in loops (2026-12-08)

`External/frostjit/Tests/Unit/jit_extra_pins.c` (`run_tests.sh` entry `jit_extra_pins`) runs self-loops that keep RSI and RDI pinned beside R12 to R15:
`b.hi`, `cbnz` and `tbnz` back edges with seven or more live registers (CoreMark's matrix loop shape), more temporaries than the
registers left beside the pins, six registers rewritten every pass, and a fault in the middle of a loop that must report every
register as it is. Each case runs once with one thread and again after a second thread starts. Differential replay compiles loops
without pins, so `verify_jit.sh` runs it under the threaded oracle and the test checks its own results against plain C. It fails
(2 checks) on a build that skips storing RSI and RDI at a memory fault exit. It runs no game.

### Short loops with their body twice (2026-12-24)

`External/frostjit/Tests/Unit/jit_loop_copy.c` (`run_tests.sh` entry `jit_loop_copy`) runs five short loops on four threads. Each first runs
long enough to get its second copy, and then ends after 1 to 9 passes: by its count, by its key or by a fault, which must report the
registers and flags of the passes that finished. `BIFROST_LOOP_COPY_AFTER=0` gives every short loop its second copy at once; use it with
`sequence_fuzz.py --programs`, and `test_jit_side_exit.sh` does. `-v` counts instructions and rules the copy out, so don't check it with
that. `jit_mt_publication` covers the stop rules and that an unchanged `mprotect` keeps such a block. None of them runs a game.

### Stall lines (2026-11-19)

`Tests/Unit/test_wait_stall.c` and `Scripts/Testing/test_wait_stall.sh` (`run_tests.sh` entry `wait_stall`) check, with the JIT and with
`--no-jit`, that `BIFROST_PROF` prints one `[stall]` line for a busy thread's futex wait and for a busy thread's `nanosleep` (with the
thread name, the futex address, a caller and the time of day), for a busy thread blocked in `read` on a pipe and on a unix socket (with
what the descriptor is), only five lines for a call site that stalls nine times (the report counts all of them, lists twelve such sites and says how many more there are), none for a thread that only waits, none without `BIFROST_PROF`, and none
for calls under a second. It fails on a build without the lines, and without the busy-thread rule. Its threads spin in CPU time and the waiters are timed from a
handshake, so it gives the same result on one core as on sixteen. It does not cover a real game.

### Restarting interrupted Linux calls

`test_sig_restart` checks that a caught `SA_RESTART` signal resumes `waitpid`, `waitid` and a blocked pipe read. It does the same for 14
other calls that wait (writes, sockets, `flock`, `sem_wait` and more), with and without the flag, and checks that calls with
nothing to wait for succeed while a timer sends signals all the time. It takes about 9 seconds.
It also checks ordinary `EINTR`, a non-restarted `poll`, a short read, a handler that changes the fd in its saved context,
and a handler that leaves with `siglongjmp`. The same fixture runs natively and through QEMU. Android guests take the same path.

`test_child_wait_signals` checks that a handler ends `waitpid` and `waitid` while the child still runs, that a stream of other signals
doesn't push out a `SIGCHLD`, and that a forked child gets none of its parent's waiting signals. It runs natively too.

### Signals and `stop()` during a JIT loop (2026-12-18)

`Tests/Apps/test_alarm_spin.c` (`run_tests.sh` entry `alarm_spin`) sets an alarm and spins in `main` until its handler runs,
then does the same inside a called function. A JIT without a way to stop single-threaded loops never gets the signal; the test
passes in about two seconds with and without the JIT. `External/frostjit/Tests/Unit/frost_cpu_api.cpp` (`make test-frost-cpu`, part of `make verify`
run in both chain layouts and with `BIFROST_NO_POLL_PAGE=1`) calls `frost::CPU::stop()` from a second thread while `run()` spins in four loop shapes (an
unconditional loop, a `cbz` to itself, a loop in a called function and a loop across two blocks) and expects `Stopped` within
five seconds. It then stops the same loops 20,000 times at random moments, which catches most runs of a dispatcher that unlocks the
poll page after it looked for requests, and checks the page itself: requests from three threads must leave a detached page alone.
It also checks that `instr_will_call_interp` gives the translator's answer for a few float and narrowing forms. Neither covers a signal that arrives while a guest callback runs above live generated frames.

### The CPU core's own runner (2026-12-18)

`make test-frost-run` runs the JIT fixtures on `frost-run` (`External/frostjit/Tests/FrostRun/`), which links only `libfrostjit.a` and uses
only `External/frostjit/Include/FrostJIT/FrostCPU.hpp`. Each fixture runs once with the JIT and once with `--no-jit`, and passes when it exits
0. 109 of the 135 fixtures run there. The other 26, listed in `External/frostjit/Scripts/Testing/test_frost_run.sh`, need a signal delivered
to their own handler, fork, interval timers, userfaultfd or a cache directory, so they still run only under `bifrost-emu`.
frost-run stops every thread for `mmap`, `munmap`, `mprotect` and thread creation, so the threaded fixtures there never
change memory while other threads run translated code. `bifrost-emu` still covers that race.

### Guest identity (2026-11-23)

`Tests/Unit/test_uname_consistency.c` (`run_tests.sh` entry `uname_consistency`) checks that `uname`, `gethostname()`,
`/proc/sys/kernel/hostname`, `/proc/sys/kernel/osrelease` and `/proc/version` agree. It also passes on a real Linux kernel. It fails on
the build before the fix (the hostname file said `bifrost`, `/proc/version` lacked the version string). The Android DNS test
`test_guest_hostname_matches_the_emulators_uname_nodename` ties the DNS service's copy of the nodename to the same header.

### System calls compared with Linux (2026-12-23)

`Scripts/Testing/test_syscall_sequences.sh` (`run_tests.sh` entry `syscall_sequences`) builds `Tests/Unit/syscall_sequences.c` for the host and for
the guest and compares what the two print. From a seed, the program makes a random but repeatable sequence of calls on files, memory,
pipes and sockets, or signals, and prints every answer. Each seed runs in the JIT, in the interpreter and inside a `BIFROST_ROOT`. To look for
new differences, give it other seeds:

```sh
bash Scripts/Testing/test_syscall_sequences.sh 1000 1100 500    # first seed, last seed, steps
```

A failure names the area, seed and call. The program works in an empty directory that its links can't lead out of. It leaves out answers
that depend on the machine, calls that wait, threads, and calls with two mistakes at once, where only the order of the checks differs. Linux
7.4 changed that order for a read or write at a negative position in a closed file.
2.2.3 differed from Linux in 129 of the 144 runs. `test_receive_bounds` holds the serious findings as a direct test.

### Stress patterns compared with Linux (2026-12-31)

`Scripts/Testing/linux_stress.py` (`run_tests.sh` entry `linux_stress`) goes further with the same idea. The programs in `Tests/Stress/` follow six
patterns: `memory`, `files`, `signals`, `processes`, `descriptors` and `threads`. Each runs on your PC's own kernel, then in the JIT, in the
interpreter and as an Android app's process, the way Asgard starts one. All have to answer the same. `threads` checks itself, since its order is
never the same twice.

```sh
python3 Scripts/Testing/linux_stress.py                                    # the seeds of the test suite
python3 Scripts/Testing/linux_stress.py --seed 1000 --minutes 10           # go on with new seeds for ten minutes
python3 Scripts/Testing/linux_stress.py --pattern signals --engine asgard  # one pattern, one way to run it
python3 Scripts/Testing/linux_stress.py --keep FOLDER                      # leave the programs there, to run one by hand
```

A failure is cut down to the few calls that cause it, and ends with the command that shows it. Linux and Bifrost run in `bwrap` (bubblewrap) with the
disk read-only except for the test's own folder. Without it, or without the cross compiler, the script says so and exits with 77.
It covers the Linux side of an Android app. Its screens and windows have a test of their own (next section).
Calls that Bifrost is known to answer differently are left out, with a comment in the program.

### Random OpenGL ES and Vulkan calls (2027-01-01)

`buffer_contents` checks what the OpenGL thunk remembers of a mapped buffer against a plain row of flags.
`Scripts/Testing/graphics_fuzz.py` (`run_tests.sh` entries `gles_fuzz` and `vulkan_fuzz`) makes random calls twice on your graphics card: directly, and
through Bifrost. Every picture, buffer, answer and error has to be the same. The programs are in `Tests/Stress/Graphics/`:

- `gles.c` (OpenGL ES 3.2): draws, buffers, maps, textures, shaders, uniforms, queries, and two contexts that share their objects.
- `vulkan.c` (Vulkan 1.3): memory and maps, transfers, draws, dispatches, descriptor sets, pipelines, render passes, queries, synchronization, and
  questions about the card. It runs twice through Bifrost: with graphics memory mapped into the program, and with copies of it
  (`BIFROST_VK_NO_PLACED=1`), as on a driver that can't do the first.

```sh
python3 Scripts/Testing/graphics_fuzz.py                                        # the seeds of the test suite, under a minute
python3 Scripts/Testing/graphics_fuzz.py --api vulkan --seed 5000 --minutes 10  # go on with new seeds for ten minutes
python3 Scripts/Testing/graphics_fuzz.py --api gles --seed 7 --seeds 1          # one again
```

It opens no window, but keeps the graphics card busy, so don't run it beside a game. A failure is cut down to the steps that cause it, and ends with
the command that shows it. Some drivers answer a sequence in two ways or crash on it without Bifrost: those seeds are listed and don't count.
It needs the cross compiler, and OpenGL ES 3.2 with its headers or Vulkan 1.3; what is missing is skipped. It covers neither windows nor
swapchains, and in Vulkan no depth buffers, several queues, ray tracing or extensions.

2.8.2 differed in all 40 OpenGL ES sequences of the suite. `gl_state` holds each of the bugs found there as a direct test.
After a change to `vulkan.c`, run its native program under the Khronos validation layer: a mistake in it looks like a bug in Bifrost.

### Screens and windows of an Android app (2026-12-31)

`Scripts/Android/android_stress.py` does the same for the Java side of Asgard. It builds a small app (`Tests/Stress/Android`), which opens and closes screens,
dialogs and popups, turns and hides its window, taps, goes Back, sends results between its screens and uses a service, often several at once.
After each step it has to show what Android shows: the right screens awake, every window there and in the right order, the focus and the tap in the
right one, no result lost. The rules are in `Model.java` and come from Android 15's source. A real phone has not been asked yet.

```sh
python3 Scripts/Android/android_stress.py                          # 8 sequences of 50 steps
python3 Scripts/Android/android_stress.py --seed 1000 --seeds 40   # other ones, to look for new bugs
python3 Scripts/Android/android_stress.py --seed 1234 --seeds 1 --show   # one, in a window you can watch
python3 Scripts/Android/android_stress.py --files --seed 1000 --seeds 10 --steps 300   # what the app saves
python3 Scripts/Android/android_stress.py --media --seed 1000 --seeds 5 --steps 30    # sound and video
python3 Scripts/Android/android_stress.py --notes --seed 1000 --seeds 7 --steps 80    # notifications
```

With `--files` the app saves instead of showing screens, often in six threads at once: files, folders and links in four of its folders, files
that stay open while they are renamed or deleted, mappings, a database, and downloads, which also have to arrive on the PC. It writes paths in
every way that means the same place, such as `/sdcard` or `/data/data`. `Tree.java` holds the rules of Linux for it, `Files.java` the rest.

With `--media` it plays tracks, short effects and sound files, and encodes sound and videos itself, puts them in files and decodes them again.
FLAC has to come back exactly, other sound with the same tone and length, and every picture of a video with its own colours. It makes no noise:
it uses no sound card, and no microphone. Whether the sound that reaches the sound card is right isn't checked.

With `--notes` it posts, updates and cancels notifications, with their channels and groups, and compares what the app and the desktop have of them.
The desktop is a part of the test, which also clicks, presses buttons and dismisses. Nothing shows on yours. The rules are in `Notes.java`, from
Android 15's source. It leaves out a foreground service's notifications, and Android's limit on how often an app may update one.

It runs without a window on your desktop, and cuts a failure down to the steps it needs. It needs what `make android-provision` installs, a display
server for the graphics card, and about 1.5 GB of disk space while it runs. It doesn't look at the picture itself, and leaves out the keyboard.

### Calls that games make every frame (2026-12-23)

`Tests/Unit/test_call_cost.c` times 30 calls in a small process and again with 6,000 mappings, 1,500 shared files, 400 descriptors,
60 threads and 20,000 translated functions. A call may take three times as long plus 20 microseconds. It compares the two with each other,
so it works on slow and busy machines. It fails on 2.2.2 (`/proc/self/statm`: 1,470 microseconds) and on 2.2.3 (155), and takes 26 now.

### Syscall names (2026-11-19)

`Scripts/Testing/test_syscall_names.sh` (`run_tests.sh` entry `syscall_names`) compares every entry of the syscall name table with
`<asm-generic/unistd.h>` on the machine (skipped without it; an entry newer than that header cannot be judged), and runs a guest that calls
`sendto`, `recvfrom`, `sendmsg` and `recvmsg` under `BIFROST_SYSCALL_TRACE` to see them under 206, 207, 211 and 212. It fails on the
build before the fix (the trace part) and on a table with `getuid` or `getrandom` under their old wrong numbers (the table part).
The same guest calls `execve` and `openat` on missing files, and the trace must show each path: `execve` reads it from x0 and
`openat` from x1. Before the 2026-12-11 fix the trace printed `execve`'s x1, the bytes of the `argv[0]` pointer, and that check
failed.

### Tracy option (2026-11-19)

`Scripts/Testing/test_tracy_profile.sh` (`run_tests.sh` entry `tracy_profile`) checks that `BIFROST_PROF=tracy` is accepted by any
build: a normal build says it needs `make USE_TRACY=1`, a Tracy build starts the profiler for the process or only for a matching
target, a target that matches nothing starts none, and neither runs the sampler. If `build/release-sdl1-gl1-tracy` exists it also runs a
program that forks 40 times with the profiler started (a smoke check: short-lived children pass without the child-side guard too).
It does not check the timeline. That was checked by hand with Tracy's `capture` and `csvexport` (built from the 0.15.0 release): zone and
thread names, GL symbol zones, frames, and the fork program with a viewer connected.

### Mid-block conditional exits (2026-11-24)

`External/frostjit/Tests/Unit/jit_side_exit.c` and `Scripts/Testing/test_jit_side_exit.sh` (`run_tests.sh` entry `jit_side_exit`, also a threaded oracle in
`make verify`) run hand-written loops (a list walk, a byte scan with four carried registers, two exits in one loop, a loop faulting
mid-iteration, one loop per ARM condition for `b.cond` on edge values, `tbz`/`tbnz` on bits 0 and 63, and a search with `fabd`, `fcmp`, `b.gt` and `fcvtzs`) against C, check that a fault shows the finished iterations' registers in the signal frame, and repeat the loops on five threads, with
exits on and off, chaining off, the ordinary frame layout and IR validation. With exits on, `-v` must report at least forty blocks formed with a
mid-block exit. `carried_flags` and `carried_flags_bit` read NZCV after an exit that comes before the loop's first flag setter (30 failures on the build before the fix of 2026-11-25). It does not cover other conditions after an `FP_CMP`, loops with an inner branch, a game, or the persistent cache (such blocks are not recorded).

### Several threads translating at once (2026-11-25)

`External/frostjit/Tests/Unit/jit_mt_compile.c` (`run_tests.sh` entry `jit_mt_compile`, also a threaded oracle in `make verify`) has eight threads run 1,200 generated
functions each, once, and 400 shared ones. Every seventh function loads from and stores to an unmapped page, with the faults counted exactly; one thread
keeps rewriting a function the others call, and one forks three times. A model in C gives every result. `jit_mt_compile.elf THREADS FUNCTIONS FORKS`
sets the sizes. One run rarely shows a race: loop it, with a small `kCodeChunk` ([contract](../../External/frostjit/Source/FrostJIT/AGENTS.md)). It does not cover
signals other than its own faults, code-cache recycling and renewal (`jit_generations`) or a game.

### Quick start (2026-12-25)

Quick start is on by default, so the suite's other tests run with it. `Scripts/Testing/test_jit_quick_start.sh` (`run_tests.sh` entry
`jit_quick_start`, a few seconds) runs 18 fixtures (integer instructions, NZCV, memory faults, calls and returns, code that is rewritten, threads) as new
code only, promoted after 32 entries and as usual, and every `jit_*` fixture that needs no arguments with `BIFROST_QUICK_START=0`: most blocks of a fixture
run a few times, so the rest of the suite reaches little of Lean's code. `-v` must report quick blocks by default, and none with the switch at 0 or without
Carry. `make verify` compares Lean and Carry with the interpreter; quick start is off in its replay. `sequence_fuzz.py` runs each case with quick start and
without, and with `--programs` also with regions, stops, signals and the disk cache. To put more tests under Lean:

```sh
BIFROST_QUICK_START=0 bash Scripts/Testing/run_tests.sh --unit --filter 'jit|thread|signal'
```

### Regions (2026-12-24)

`Scripts/Testing/test_jit_regions.sh` (`run_tests.sh` entry `jit_regions`, about 1 s) runs `jit_return_ring`, `jit_late_registers`, `jit_nzcv_fault`,
`jit_carry_follow` and `jit_region_vote` with `BIFROST_REGIONS=1` and thresholds low enough for regions to form: as they are, with IR validation, without register passing and
without the return ring. `-v` must report regions there, and none without the switch or with `BIFROST_REGIONS=0`. `jit_late_registers` faults between two writes of a
constant to the same registers, in a leaf and with x30 among them, and its handler must see the first one. `jit_region_vote` has a hot loop whose indirect branch
is reached by 12 of 20 passes, mostly with one target, and must become a region; with `rarely` 8 of 20 reach it and no region may follow it. With `even` half of the
passes leave a block at its first branch, and it must not become a region; with `back` two handlers return to a loop, and their regions must end at the branch that
closes it (at most 32 instructions each). With `out` two handlers return to a function that returns at once: a region may follow those returns, but none may beside a second
thread (`out-mt`). `even` runs without quick start, whose counts rightly find a region behind the branch. To put every JIT test under regions, set the same three variables
for the runner:

```sh
BIFROST_REGIONS=1 BIFROST_CARRY_AFTER=32 BIFROST_REGION_AFTER=128 bash Scripts/Testing/run_tests.sh --unit --filter 'jit|thread|signal'
```

All of them pass that way. Not covered: a game.

### Carry follows the hot side of an exit (2026-11-24)

`External/frostjit/Tests/Unit/jit_carry_follow.c` and `Scripts/Testing/test_jit_carry_follow.sh` (`run_tests.sh` entry `jit_carry_follow`, also a threaded oracle in
`make verify`) run loops with a forward `cbnz`, `tbnz` or `b.ne` whose direction comes from a pattern array (always taken, never, taken for bit 1
only, alternating, mostly), in phases so a branch is flipped and flipped back, and a loop that reads a flag set before the branch on both sides of
it, and a loop with a call before the branch and one at its target (the flipped block reaches the two-call limit at that call), against C, then repeat them on four threads (each with its own pattern array: a shared one made the fixture fail with Carry off). They run with
`BIFROST_CARRY=1`, with `BIFROST_NO_CARRY_FOLLOW=1`, with Carry off, with chaining off, in the ordinary frame layout, with IR validation and with
register passing off, all with `BIFROST_CARRY_AFTER=0` (Carry on the first translation); with the feature on, `-v` must report at least one flipped
branch. Another run keeps the defaults: `-v` must report blocks given Carry and blocks whose
branches quick start knew. With `BIFROST_QUICK_START=0` it must report a flipped branch and no known one. The `loop` and `loop-mt`
modes run a loop that closes only through a followed `b.ne`, entered also past its head so a second block holds that branch: with Carry
at once, `-v` must report exactly one flipped branch, and they must pass with chaining off. The `jump` and `jump-mt` modes jump back
to a call followed by a mostly taken `cbnz`: `-v` must report a followed jump and a flipped branch, also with `BIFROST_NO_CHAIN_SKIP=1`,
where the block goes on past the call and the branch lies below the block's start. `jit_side_exit` gained `flag_live`, `flag_dead`,
`flag_live_bit` and `cover_exit` for the exit flag store and the guard cover. They do not cover a game or the persistent cache (blocks with mid-block
exits are not recorded).

### Register passing (2026-11-24)

`External/frostjit/Tests/Unit/jit_reg_pass.c` and `Scripts/Testing/test_jit_reg_pass.sh` (`run_tests.sh` entry `jit_reg_pass`, also a threaded oracle in `make verify`) run
hand-written block chains (unconditional branches, a diamond, registers moved between each other across edges, a call in the middle of a chain,
a block reading registers three predecessors write, a register handed over blocks that do not touch it, a block whose predecessors hold different
parts of its entry registers, a pinned loop with changing and invariant inputs, and a loop faulting mid-iteration) against C, check that the signal frame shows the finished
iterations' registers, and repeat them on four threads. They run with `BIFROST_CARRY=1`, with `BIFROST_NO_REG_PASS=1`, with `BIFROST_REG_PASS_THROUGH=1`, with `BIFROST_NO_REG_PASS_PARTIAL=1`, with Carry off, with
chaining off, in the ordinary frame layout, with IR validation and with mid-block exits off, all with `BIFROST_CARRY_AFTER=0`; with the feature on,
`-v` must report at least twenty chain edges into a register entry and at least one into a partial-entry stub.
A separate run without statistics exercises clean loop entry, since counting entries adds work before the pin loads.
A last run keeps the default, Lean first: `-v` must report blocks given Carry and chain edges into a register entry. It does not cover the persistent cache (blocks with register entries are not recorded) or a game.

### NZCV at a fault inside a block (2026-11-29, 2026-12-30)

`External/frostjit/Tests/Unit/jit_nzcv_fault.c` (`run_tests.sh` entry `jit_nzcv_fault`, also a threaded oracle in `make verify`) sets the flags with `cmp`, `cmn` or `tst`
(64 and 32 bits, register and immediate operands, all four flags), faults on a load or store, and sets them again; the handler checks the NZCV, pc and
x19 of the signal frame. It also covers a load that overwrites a compare input, a fault on the second access, and a control whose input is rewritten
before the access. A separate SIGILL probe branches to a reserved word followed by a compare. Its signal frame must show the preceding
block's flags, not the cleared flags from before that block. The memory probes run 3,000 rounds, so the probes are translated with Carry too. Four loops that start with a load or store fault on
their first to sixth pass, and a timer stops three others at their head: the first pass must show the entry's flags, a later one those of the pass before.
Eleven loops that copy memory (bytes to pairs of Q registers, post- and pre-index) meet a closed page at the load or the store of each pass; the handler
opens it, so the copy also has to come out right. All of this runs plain, with tagged addresses, and with a second thread.
`-v` prints how many fault exits recompute the flags; QEMU passes it.

### Wild pointers without a bound check, and wild jumps (2026-11-29, 2026-12-27)

`External/frostjit/Tests/Unit/jit_wild_pointer.c` (`run_tests.sh` entry `jit_wild_pointer`, also a threaded oracle in `make verify`) loads and stores through addresses
above the 48-bit user range with a zero top byte, 3,000 times each, and checks that every one raises SIGSEGV with that address and pc and that the
program goes on. QEMU agrees on the faults and pcs but reports address 0 (it passes on the host's non-canonical fault); an Arm phone passes all of
it. Then it calls addresses without code: a misaligned one must be SIGBUS BUS_ADRALN, a page without execute permission SEGV_ACCERR, and a branch
through a tagged pointer must arrive, with no tag left in the PC. `test_userfaultfd` warms its
hot loop before it opens the first userfaultfd, so that loop's unchecked code must fault on the host's userfaultfd, or be replaced where the host has none.

### Writers during a userfaultfd move (2026-12-21)

`Tests/Unit/test_userfaultfd_threads.c` (`run_tests.sh` entry `userfaultfd_threads`) keeps three threads counting in a range while it is registered,
moved away and refilled, as ART's moving collector does. A lost write or an old page shows as a wrong count. It passes on the host kernel. An early
version of the unchecked Android path failed it with 6 to 49 wrong counts in three seconds. It is skipped where the host refuses userfaultfd, as
Docker does by default. `test_userfaultfd` also checks that pages never touched before registration are missing, and
that a mapping placed over a registered range is not registered.

### Guard gap below guest memory (2026-11-29)

`External/frostjit/Tests/Unit/jit_window_bounds.c` (`run_tests.sh` entry `window_bounds`, also in `make verify`) loads and stores at 0xfffffffffffff000,
0xffffffffffffff00 and 2^64 - 1 GiB, and through a negative offset from zero, at every width, and checks for SIGSEGV with the guest address. Its first
pass runs code without the bound check, so these addresses wrap below guest memory into the empty gap there; its second pass runs after a userfaultfd,
with the check in `make verify` or on a host that refuses userfaultfd. Before the gap existed the first pass failed 72 of 72 checks: the accesses read and wrote the JIT's header page instead. QEMU passes it.
`--filter jit` does not select it.

### Carry loop report (2026-11-24)

`Tests/Unit/carry_loop.c` and `Scripts/Testing/test_carry_report.sh` (`run_tests.sh` entry `carry_report`) run a hand-written four-block loop over five
registers with `BIFROST_PROF=1 BIFROST_PC_HIST=1` and check that the first `[carry] loop` line has at least two blocks, at least 50% of the JIT
samples and five to eight registers, and that nothing prints without `BIFROST_PC_HIST`. It fails on a build without the report. It does not
check the exit counts, loops through calls or any real program.

### Guest instruction counts (2026-11-23)

`External/frostjit/Tests/Unit/jit_stats_count.c` and `Scripts/Testing/test_jit_instruction_count.sh` (`run_tests.sh` entry
`jit_instruction_count`) check that `BIFROST_PROF` prints its report at exit without `-v` (the waiting report with the JIT
and with `--no-jit`, the JIT sample report with the JIT), that nothing prints without it, and that the JIT's `-v`
guest-instruction count for a self-loop-and-call workload matches the interpreter's count for the same program (it is
exactly equal on this build; the check allows 2 %). It fails on the build before the fix (a report only under `-v`, and a
count around a thousandth of the interpreter's). It does not check that `BIFROST_PROF` alone leaves the counters out
(that is timing, not output), and it does not cover blocks served from the persistent JIT cache, which
are not counted.

### Waiting report (2026-11-19)

`Tests/Unit/test_wait_profile.c` runs five threads that each sleep, wait on a futex, wait in poll, block on a pipe or compute for
0.6 s. `Scripts/Testing/test_wait_profile.sh` (`run_tests.sh` entry `wait_profile`) runs it under `BIFROST_PROF=1`, with the JIT and
with `--no-jit`, and checks that the report charges each thread at least half of its lifetime to the right kind, and that nothing
prints without `BIFROST_PROF`. It fails on a build without the report. It does not cover the GL thunk column, Binder ioctls, or an app.

### `/proc/self/maps` stays current (2026-11-19)

`Tests/Unit/test_proc_maps_live.c` (`run_tests.sh` entry `test_proc_maps_live`) reads `/proc/self/maps` after each anonymous
mmap, mprotect, MAP_FIXED replacement, file mapping, munmap and `brk` change and expects the next read to show it, 300 map and unmap
pairs in a row, 50 reads with no change that must return the same text, and 40 forks while two threads read maps (every child
must read maps and exit). It passes natively on Linux. With the invalidation calls removed from `Memory`'s mapping index it fails.
The maps list is cached between changes of the guest's mappings (`Memory/AGENTS.md`), so this is the guard against a stale list.

### Address tags stripped late

`Scripts/Testing/test_jit_lazy_tag.sh` (`run_tests.sh` entry `jit_lazy_tag`) runs the tagged-address fixtures with tags stripped
after a failed bounds check, as Android apps run, and checks that this path was compiled.

### Host-native memcpy, memmove and memset (2026-11-16)

`External/frostjit/Tests/Unit/jit_native_libc.c` (`make verify` runs it too, with the native path off) checks results against byte loops at
12 sizes from 1 KiB to 1 MiB and several alignments, overlapping moves both ways, an overlapping `memcpy`, the end of a
mapping, a read-only destination and unreadable or `PROT_NONE` ranges (which must still fault in the guest routine), live
callee-saved values and nested calls; `Tests/Unit/test_native_libc_mt.c` does it on five threads.
`Scripts/Testing/test_jit_native_libc.sh` (`run_tests.sh` entry `jit_native_libc`, under a minute with the interpreter run)
runs them with the native path on (the stats line must show calls), off (`BIFROST_NO_NATIVE_LIBC=1`), under `--no-jit` and
under `BIFROST_JIT_VERIFY` (the last two must show none), and the glibc dynamic build
`Tests/Unit/jit_native_libc_glibc.elf` (ifunc-resolved routines, needs the rootfs).
`Scripts/Android/test_android_native_libc.sh` (by hand, like `test_android_bionic.sh`; needs clang, lld and the pinned
runtime, about 7 s) builds `Tests/Unit/android_bionic_memory.c` against the actual Bionic `libc.so` and runs it through
`linker64` with the native path on (410 checks, 414 native calls), off and under the interpreter.

### Free Bionic mutexes (2026-12-24)

`Scripts/Android/test_android_native_mutex.sh` (by hand; needs clang, lld and the pinned runtime; a few seconds) runs
`Tests/Unit/android_bionic_mutex.c` against the fetched Bionic and, when they are here, the system image's and the one with the fast time
conversion. It checks the mutex's contents and the results of each call, six threads on one mutex, condition variables, misplaced and
inaccessible mutexes and a hook over `pthread_mutex_lock`, with the native entry on, off, with checked accesses, without the return ring and in the interpreter. A Bionic
whose code isn't known fails it. `BENCH=1` prints the time of a lock and unlock pair with the entry off and on.

### Runs of scalar float math (2026-12-25)

`jit_fp_runs` (in the suite and `make verify`) does each run of operations as a whole and one at a time, for numbers, zeros,
infinities and NaNs, and compares every bit. The same goes for a run with a load or store in the middle, with a good and a bad
address: the signal handler must find the same registers. It also checks `fcmp` with `fcsel` and `csel` for all conditions, and a pair load that
faults halfway. QEMU fails that last check, because it writes the first register; Arm allows both.

`jit_simd_fp_runs` (also in both) does the same for vector operations: runs with more old values than two registers keep, results of which only one
lane is read again, more vectors than the host has registers, and Q loads and stores in the middle. Most cases have the NaN in one lane only.

### Bionic's sincosf (2026-12-25)

`Scripts/Android/test_android_native_sincosf.sh` (by hand; needs clang, lld and the pinned runtime; a few seconds) runs
`Tests/Unit/android_bionic_sincosf.c` against the fetched Bionic and the system image's. The results must have the same bits with the native entry on, off
and in the interpreter, for angles of every size, every rounding mode, both results in one place and addresses that fault. A Bionic whose code
isn't known fails it. `ALL=1` tries every angle the native entry takes; `BENCH=1` prints the time of a call with the entry off and on.

### Host-native inflate (2026-12-23)

`Scripts/Android/test_android_native_inflate.sh` (by hand; needs the musl cross compiler and the system image's `libz.so`, or
`BIFROST_LIBZ=FILE`; about half a minute) runs `Tests/Unit/android_native_inflate.c`. The fixture maps Android's `libz.so` itself,
compresses random data with it and unpacks it in pieces of random size: raw, zlib and gzip streams, small windows, dictionaries,
every flush mode, damaged and cut-off input, copied and reset streams, and the places where the native path has a rule of its own.
It hashes everything a caller can see after each call. The hashes must be the same with the native path on, off and under the
interpreter. The fixture also runs in `qemu-aarch64`, for a comparison with another emulator. `inflateMark` is left out for a
stream that has already failed, the one answer that differs. A `bench` argument prints speeds.

### JIT emitter slow paths (2026-11-17)

`Tests/Unit/jit_emitter_slow_paths.cpp` (`run_tests.sh` entry `jit_emitter_slow_paths`, a few seconds) emits the JIT's
helper-call sequences into a code buffer, runs them and checks them against the plain x86 result: `emit_call_aligned` keeps
the flags and the stack alignment for 0 to 3 pushes, the store slow path passes the value for any source register, the
load slow path matches the fast path for 1, 2, 4 and 8 bytes with and without sign extension, and both pass the address
from any register, RDI and RSI included. Guest code does not reach
these paths today, so no guest fixture covers them. It does not check the other emitters.

### Persistent JIT cache (2026-10-26)

`Scripts/Testing/test_jit_disk_cache.sh` (`run_tests.sh` entry `jit_disk_cache`, about 2 s) runs
`External/frostjit/Tests/Unit/jit_dispatch_cache_growth.elf` with the cache in a temporary directory: a recording run, a reuse
run (over 90 % hits, and hot ones compiled again with Carry), verify mode (no mismatch), a segment without its index, damaged `main.bin` and truncated segments (rejected, results
correct), a 512 KiB budget (file bytes on disk stay within it), two concurrent writers and their merge, a codegen
switch (separate fingerprint), `External/frostjit/Tests/Unit/jit_disk_cache_order.elf` loading blocks in groups (in order, on four threads, with the code ahead
rewritten or its file cut short), `External/frostjit/Tests/Unit/jit_disk_cache_relocated.elf` mapping one code page from a file at
0x10000000 and then 0x7000000000 (verify finds the record equal to a fresh compile, the high mapping reuses it;
the previous distance-based immediate rule failed this). It also runs that fixture with a parked thread:
the code around its loop must pass verification and replay at the second address (loops themselves are not recorded). With
`BIFROST_CARRY=0`, reused code may take at most 1.2 times the bytes per instruction of compiled code. `test_userfaultfd.elf` records with the host's
userfaultfd and runs again with it refused, where no record without page checks may be used. The script checks a fourth build whose budget holds about two of the three existing directories
(older ones pruned, nothing it records dropped), the cleanup for all applications (another build's code goes after a week, the
longest unused go at the total limit, a running program's cache and directories with unknown files stay) and a group-writable cache directory (cache off, program
unaffected). It sets `BIFROST_JIT_DISK_CACHE_DRAIN=1`, so every run records all it queued. It does not cover Android apps, code-cache renewals in a game or
network filesystems; [JIT.md](../../External/frostjit/Docs/JIT.md#persistent-translation-cache)
records the manual checks.

### Thread memory and the guest's RAM view (2026-10-25)

`test_thread_memory.sh` runs 1 and 200 idle guest threads and reads the emulator's peak RSS from `/proc`; the 200-thread run
may exceed the 1-thread run by at most 120 MB (28 MB now, 352 MB before the decode cache became lazy; the script
fails on the old build). `test_guest_memory.sh` checks the policy function on the host (cap, pressure, inconsistent
and empty hosts) and then `/proc/meminfo` against `sysinfo` inside the guest at the default cap, 2048 MB and no cap
(toybox's field order, `free <= available <= total`, no swap, the expected total).

### Code-chunk recycling (2026-12-02)

`test_jit_generations.sh` and `test_jit_cache.sh` keep their fixtures and budgets, but a 1 MiB cache now recycles its chunks instead of being
replaced. The default layout must show at least 20 recycling rounds and release any instance it did replace. In the ordinary-frame layout
(`BIFROST_NO_CHAIN_SKIP=1`) threads stay in generated frames, so the first drain never finishes, the instance is replaced once after
`kDrainPatience` and falls back to the interpreter as before; only correctness is checked there. `test_jit_cache.sh` expects recycling at 1 MiB and
none at 64 MiB, and at 1 MiB at least one jump-target record forgotten by a rebuild (`records_swept=`). Running the `--filter jit` set with `BIFROST_JIT_CACHE_MB=1` exported puts every test that does not choose its own budget under
constant recycling.

### Code-cache generations (2026-10-25)

`External/frostjit/Tests/Unit/jit_cache_generations.c`, run by `Scripts/Testing/test_jit_generations.sh` (about 8 s), forces a
1 MiB code budget so the shared JIT is replaced about 500 times while threads sleep in nanosleep and futex,
one waits in a futex inside a nested call, two run nested call loops that compile throughout, the main thread
rewrites code with instruction-cache maintenance, a 3 ms timer delivers signals, and a child forks afterwards;
every result is checked. The default layout must release each retired generation; the ordinary-frame layout
(`BIFROST_NO_CHAIN_SKIP=1`) keeps only the first and falls back, which the script accepts. `test_jit_cache.sh` then
expected renewals at a 1 MiB budget (recycling since 2026-12-02, above).

Run on the final build: the 333 unit, integration, toybox and real-world runs (`--quick`) passed at the default
budget. With `BIFROST_JIT_CACHE_MB=1`, 332 of those 333 passed (the one failure was a Tier-2 test, removed since), and the 22 dynamic-linking runs selected with
`--filter 'test_dyn|hello_dyn|dlopen|dladdr'` passed. The generations fixture also passed 20 of 20 repeated runs
pinned to different CPU sets, three at a time. `make verify` reported two failures, both present before this
change: `jit_bfm_extract` times out (exit 124; the 95 s against the 30 s limit recorded on 2026-10-23, not
re-measured on the old tree), and `jit_dispatch_cache_growth` is a threaded fixture that `verify_jit.sh` runs
under differential replay, which logs a PC divergence and "suspended" (identical output from the pre-change
binary). The full strict suite and the Android tests were not run. One real game, Melon Playground, ran five
minutes on this build while being played and stayed up (memory numbers in [JIT.md](../../External/frostjit/Docs/JIT.md)).

## Running tests

### Focused checks

Run these from the checkout with the corresponding fixtures installed:

```sh
bash Scripts/Testing/run_tests.sh --strict --filter 'jit_disk_cache|jit_carry_follow'
python3 Scripts/Android/test_asgard.py  # shared Binder broker, including thread-slot reuse
make -C External/frostjit check MUSL_CC=$PWD/Tools/aarch64-linux-musl-cross/bin/aarch64-linux-musl-gcc  # the CPU core alone
```

The cache tests check reuse and promotion, not launch speed. The [Binder tests](Android/ANDROID_BINDER.md#verification)
build their own guest fixtures with Clang, LLD and the musl cross headers. They need a provisioned
Bionic rootfs and exercise both engines.

### The whole suite on a fresh machine

On a new Linux machine, two commands run everything, with no display, GPU or sound needed:

```sh
Scripts/Setup/install-deps.sh --yes --no-asgard --tests    # packages (apt, dnf, zypper or pacman; sudo; no questions)
make check-fresh                                     # builds, provisions, runs every stage, prints a summary
```

`make check-fresh` builds the emulator, fetches the glibc and musl cross toolchains, the Debian arm64 libraries and programs the
tests need, builds the rootfs, then runs the host tests, the JIT runner, the interpreter runner and
`make verify`. A failing stage does not stop the later ones. It ends with a table of stages and the name of every skipped
test, and exits 1 if a stage failed or a test skipped for a reason other than the six below. Logs are in
`build/check-fresh/`. `--quick` runs only the host tests and the JIT runner. Run it a second time and it reuses what it
fetched.

Six tests skip on a machine without a window system, an input device or a GPU, because they cannot run there:
`gles_native_fence` (needs an EGL extension that software rendering lacks), `android_surface` (needs SDL3 and a window),
`vulkan_texture` (needs a window that can present Vulkan), `vulkan_raytracing` (needs a driver with ray queries), and
`wayland_bridge` and `wayland_input` (need a Wayland compositor; the second also needs an input seat). Run them on a desktop
session. A seventh, `xwayland_wire`, is not run because it needs the real arm64 X11 libraries in the rootfs, which no setup
script installs; CI treats it as optional too. The other GL tests run on any
machine: with no display the runner uses Mesa's display-less EGL, on the CPU if there is no GPU.

The dnf, zypper and pacman package names in `install-deps.sh --tests` have not been run.

Additional standalone regressions build their own fixtures in temporary
directories and exercise the current emulator (`BIFROST_EMU` can override it):

```sh
./Scripts/Testing/test_rootfs_discovery.sh  # dynamic programs find a rootfs without flags
./Scripts/Testing/test_rootfs_install.sh    # install-rootfs.sh output runs from an installed layout
./Scripts/Testing/test_guest_cwd.sh         # getcwd/cd follow the host cwd without a sandbox
./Scripts/Android/test_android_super.py        # dynamic-partition unpacker vs a synthetic image (--compare SUPER.img: vs lpunpack)
./Scripts/Android/test_android_adapter_exports.py # the built managed libGLESv2.so exports every core ES 2.0-3.2 command and libandroid.so exports ASurfaceControl_createFromWindow (an app library's missing import fails its whole dlopen)
./Scripts/Android/test_android_provisioning.py  # asgard setup: the steps a tree lacks and running them (fake commands), tied to the Makefile and the installer
./Scripts/Android/test_android_pairing.py       # an installed Asgard warns when the emulator running it is not the build it was installed for (recorded digest, silencing, what is not judged)
./Scripts/Android/test_android_gamepad.py     # the library's gamepad control: pad states to actions, repeat, stick, keys per widget (offline)
./Scripts/Android/test_download_progress.py    # asgard-setup's download progress lines (terminal and piped), and resumable fetch against a local HTTP server
./Scripts/Android/test_file_digests.py         # launch-time file hashes are reused only while size, mtime, ctime and inode are unchanged (same-size edit with mtime restored, replacement, recent file, a second process beside one with queued writes, unusable cache)
./Scripts/Android/test_asgard_stale_broker.py  # a broker an upgrade left running: restarted when idle, refused when busy; realm stop --force; the realm idle timeout (an idle realm ends, an attached app keeps it, its own services do not, a control request restarts the clock, 0 and a bad value, an emulator without the option); a broker that cannot start reports its exit and output (both start paths)
./Scripts/Android/test_asgard_process_host.py   # service children carry --asgard-service-parent and die with a killed supervisor (real emulator, plus a control)
./Scripts/Android/test_android_notify.py        # an app's notification reaches the desktop cleaned and limited, only while its Notifications setting is allow: the notifier with a stand-in bus, the supervisor's operations over their socket, and a private bus with a stand-in service whose click, button and dismissal come back
./Scripts/Android/test_android_links.py         # links from the browser: which schemes an app may have, the hidden desktop entry, which running app a link goes to, and that none is printed
./Scripts/Android/test_android_benchmark.py     # recorded benchmarks: which files count, how recordings are named, what a comparison may claim, what a launch says about itself, and `asgard benchmark`
./Scripts/Android/test_android_playtime.py      # time played: only the time in front counts, totals outlive the session records and the app, and `asgard stats`
./Scripts/Android/test_android_crash.py         # why an app crashed, read from logs shortened from real sessions, and a crash report without what names the person
./Scripts/Android/test_appimage_installer.py    # the installer AppImage lists the steps it really takes, over a stand-in payload: an update that keeps its Android files lists no Android step, and the licenses are installed, refreshed and removed with it
QT_QPA_PLATFORM=offscreen ./Scripts/Android/test_android_document_import.py  # an app gets private copies of the files picked in the desktop's file window and cannot change the originals: the requests, their limits, the supervisor's operations over a socket, and the window offscreen
./Scripts/Android/test_media_publish.py         # a MediaStore picture or download is hard-linked (copied on another disk) into ~/Bifrost/Pictures/<app> or ~/Bifrost/Downloads/<app> under a free name, off the supervisor's request loop, and nothing outside DCIM/Pictures/Download, no symlink at any step, no special or oversized file
make test-shader-index-conversion               # the int() rewrite glCompileShader retries a rejected ES 3.x source with; gles_uint_index (run_tests.sh) checks it through the thunk on the host driver
make test-android-wheel-gestures               # wheel/pinch/middle-drag as two-finger gestures (SDL-free); test-android-sdl-backend checks them through the backend
make test-android-pad-cursor                   # the gamepad touch cursor (SDL-free): Start+Select chord, modes, stick, fingers, edge crop; test-android-sdl-backend plays it through the backend
make test-android-sdl-backend                  # fake SDL: same-pixel desktop scale changes do not send an Android resize; fullscreen, saved size and teardown
make test-android-x11-layers                   # layers on a real X server (Xwayland will do; skips without one): fit, scaling, blending, stacking, resizing, and when a window manager's resize request is answered; a small window that takes no focus
make test-android-vulkan-window                # VulkanWindow on the host's driver: format, size and colours of frames read back from an X11 window (skips without a driver; no pixels without an X server)
make test-android-properties                   # which property source wins: the image, Bifrost's device identity and defaults, the host's time zone, then an app's saved overrides
make test-android-window-size                  # the remembered window size file (SDL-free): load/store, damaged files, fitting to the room; test-android-sdl-backend restores and saves it through the backend
./Scripts/Testing/test_window_stats.sh         # window stats modes, overlay, sensors and the benchmark recorder (about 25 s; SDL probes stay offscreen unless SDL_VIDEODRIVER says otherwise; exit 77 without host SDL2)
./Scripts/Testing/test_rootfs_profile.sh   # named rootfs profiles: install, list, select, errors, uninstall (exit 77 without the fetched toolchains)
./Scripts/Testing/test_binfmt.sh           # bifrost-emu --binfmt with the real kernel, in a user namespace with its own list (Linux 6.7): on, twice, the saved line, off, another entry in the way
./Scripts/Testing/test_setup_rootfs.sh     # bifrost-emu --setup-rootfs installs, uninstalls, runs a packaged installer from the cache, reports a missing one, and names a program's missing libraries
./Scripts/Testing/test_guest_env.sh         # the guest gets the caller's environment (curated one in a sandbox)
./Scripts/Testing/test_interp_elf_validation.sh # a malformed PT_INTERP file (bad segment range, header table past the file, non-AArch64) ends the launch with an "interpreter:" error, not a host fault; a valid one still loads
./Scripts/Testing/test_elf_bss_only.sh     # GNU ld executables and interpreters with a zero-filled segment whose nominal file offset is past EOF
./Scripts/Testing/test_exec_jit.sh          # programs started by execve run under the JIT (exit 77 without the busybox fixture)
./Scripts/Testing/test_apk_launch.sh        # bifrost-emu app.apk hands the package to Asgard (stub)
./Scripts/Testing/test_host_cpu_models.sh   # JIT fixtures on older x86-64 CPUs under qemu-x86_64; exit 77 if it cannot run
python3 Scripts/Testing/sequence_fuzz.py --programs --seed 1 --batches 10  # the same as small random programs: nested loops, branches, early exits, calls, loads, stores and atomics, run 3,000 times by the JIT so hot blocks are recompiled, alone and beside a second thread, and again with stops at interpreter steps, with regions, with a signal every 100 microseconds and with code from the disk cache; every second batch uses tagged addresses as Android apps do; needs what the next line needs
python3 Scripts/Testing/sequence_fuzz.py --programs --adb --seed 1 --batches 6  # the same with an Arm phone on adb as the reference instead of QEMU; it removes its files from the phone. Use it after a change to barriers, atomics or signals
python3 Scripts/Testing/sequence_fuzz.py --programs --extras faults --seed 1  # one of the program features alone (indirect, faults, smc, threads, or faults,wild; all by default), to narrow a mismatch down
python3 Scripts/Testing/sequence_fuzz.py --seed 1 --batches 5  # random A64 sequences (immediate, register, FP/SIMD groups) under qemu-aarch64, the JIT and the interpreter, every register compared; mismatches are classified (jit, shared, split, signal), shrunk and written to build/sequence-fuzz; needs qemu-aarch64 and the musl cross compiler; QEMU is a reference, not the Arm manual
make test-audio-declick                     # a stream leaving or rejoining the mix never steps the output (no sound device needed)
make test-audio-frame-counters              # the mixer: fixed 48 kHz stereo output, channel and rate conversion, frame counts, delay and drain (dummy SDL driver)
bash Scripts/Testing/run_tests.sh --filter linux_audio # SDL callback buffers, lock and pause; also queue, ALSA, Pulse and OSS
bash Scripts/Testing/run_tests.sh --filter gles_compressed # ETC1/ETC2 and ASTC textures decoded by Bifrost against the driver's own decoder, headless: every colour format and footprint, mips, edge blocks, sub-images, arrays, cube faces and unpack buffers, and the app's GL state after each upload; again with a chosen card name (BIFROST_GPU_NAME); needs GLES 3.1
bash Scripts/Testing/run_tests.sh --filter vulkan_large_calls  # long lists, chained structs with pointers, ignored junk pointers and unusual results through the Vulkan thunk, headless; needs Vulkan 1.3
bash Scripts/Testing/run_tests.sh --filter vulkan_raytracing   # ray queries, a descriptor buffer and a ray tracing pipeline, checked by where the rays hit, headless; exit 77 without VK_KHR_ray_query
bash Scripts/Testing/run_tests.sh --filter graphics_card    # which card a guest draws on, with a stand-in second card (skipped without a dedicated one)
bash Scripts/Testing/run_tests.sh --filter vulkan_gpu_name  # a chosen graphics card name (BIFROST_GPU_NAME) in every Vulkan properties query, with the other fields unchanged; exit 77 without Vulkan
bash Scripts/Testing/run_tests.sh --filter vulkan_etc2  # ETC2 textures through the Vulkan thunk, headless: the feature, every format, and uploads read back texel by texel; decoded by RADV, by the thunk's shader (vulkan_etc2_shader) and by its CPU decoder (vulkan_etc2_cpu)
bash Scripts/Testing/run_tests.sh --filter vulkan_astc  # ASTC textures through the Vulkan thunk, headless: queries, device creation, uploads of four footprints with mips, edge blocks and padded rows, and 1000 regions in one submit, sampled back; transcoded on the GPU and again on the CPU (vulkan_astc_cpu), and uploads while another thread maps their memory (vulkan_astc_map_race) (needs a Vulkan driver; exit 77 without ASTC and BC7)
make test-astc-bc7-transcode                # ASTC LDR decoder (hand-built blocks, unquantization tables, fuzz), BC7 encoder (every mode packed and decoded by an independent decoder) and the strip transcoder; not compared with ARM's decoder or a GPU
./Scripts/Testing/test_asgard_install.py    # install-asgard.py install, update, removal, provisioning checks and microG download (fake checkout, offline)
./Scripts/Testing/test_install_deps.py      # install-deps.sh per package manager, with fake managers (offline); tools/libraries found without their package, find-host-tools.sh, fetch-sdl3.py's window-system check
./Scripts/Testing/test_rootfs_library_fetch.py # the rootfs library fetchers and install-rootfs.sh --full against a broken or changed mirror, and libraries added for one program (offline)
./Scripts/Testing/test_missing_symbol.sh    # a missing library function is named when called (status 127); needs the glibc rootfs
./Scripts/Testing/test_text_relocations.sh  # a library that stores an address in its own code; no memory is writable and executable; needs the glibc rootfs
./Scripts/Testing/test_late_tls.sh          # late GD/TLSDESC and rejected initial-exec
./Scripts/Testing/test_late_tls_pthread.sh  # existing/new threads, reuse, pointer/alignment/weak cases
./Scripts/Testing/run_thunk_compat.sh       # SDL/GL/Vulkan ABI probes in both modes
./Scripts/Testing/run_thunk_soak.sh 64      # repeated SDL window/mapping/thread lifecycle
```

The TLS scripts require the AArch64 glibc compiler; pthread tests also need
rootfs glibc libraries. Thunk scripts require an SDL2/GL-enabled emulator and
the musl cross compiler. The SDL soak uses the dummy video driver and does
not establish long-duration interactive game stability.

```bash
make check                 # standard JIT suite
make check-quick           # JIT suite without the five benchmarks
make check-nojit           # quick suite using the interpreter
make check-fwd              # quick suite with BIFROST_ENABLE_FWD=1
make ci                    # guest-correctness gate including sandbox and glibc dynamic checks
make verify                # strict JIT/interpreter differential gate
make core-include-check    # the CPU core compiles with its own headers only (part of make verify)
make test-frost-run        # the JIT fixtures on frost-run, the core's own runner, with and without the JIT (part of make verify)
make test-frostinst        # FrostInst: the x86 instructions that run for about 300 common pieces of ARM64 code, against their listing (part of make verify)
make frostinst-update      # writes a new listing, after a change that is meant to alter that code
make frostinst-show CODE='subs x0, x0, #1; b.ne .-4' GIVEN='x0 = 6'  # the x86 code of any ARM64 code
make frostinst-race        # times the listing's loops beside the version before your change, or OLD=commit

bash Scripts/Testing/run_tests.sh --unit                 # focused JIT regressions
bash Scripts/Testing/run_tests.sh --unit --strict        # fail if a selected fixture is missing
bash Scripts/Testing/run_tests.sh --integration          # integration tests
bash Scripts/Testing/run_tests.sh --dynamic              # dynamic-linker tests
bash Scripts/Testing/run_tests.sh --filter 'sig|brk|pipe' # filter test names
bash Scripts/Testing/run_tests.sh --no-jit --quick       # interpreter quick suite
bash Scripts/Testing/run_tests.sh --jobs 1               # one test at a time
bash Scripts/Testing/run_tests.sh --help                 # all runner options
```

`make check-nojit` and `make check-fwd` use quick mode. To include
benchmarks in either mode, invoke the script directly with `--no-jit` or
`--fwd` and omit `--quick`.

The runner does several tests at a time: half as many as there are CPUs, 8 at most, or what `--jobs N` says. The full suite took
about 2 minutes on a Ryzen 7 5800X3D, and 5 to 6 one by one. The results are listed in the usual order. Tests that measure time, open windows,
or use the GPU or the sound card follow one by one: add a new one of that kind to `ALONE_TESTS` in the script. A test that runs out of time beside
others is tried again alone (`AGAIN` in the list). Any other failure counts at once, because a crash that needs a busy machine is a bug too.

A new test must not share anything with the others: take temporary files from `mktemp` and ports from the system (port 0).

The default runner includes interactive and real-world categories. It
attempts to fetch the BusyBox fixture when missing; set a name filter to
avoid this setup step. Dynamic tests are enabled when `rootfs/lib` and
the corresponding guest binaries are present. SDL/GL tests report a skip
when the host display or required APIs are unavailable.

`--strict` makes a missing selected guest binary a failure. Use
`--allow-missing REGEX` only for named external fixture bundles that are
intentionally optional; each such omission is printed as a skip. Exit 77
remains an environment skip for display/driver tests, SDL tests in a build
without host SDL2, and host scripts whose fetched fixtures or toolchains are
absent; a missing emulator stays a failure. JIT-only cases remain skipped
under `--no-jit`. Host harnesses that link `libbifrost.a` build and link the library of the
configuration under test (`Scripts/Testing/host_library.sh`: the build directory of `BIFROST_EMU`,
headless when run by hand), which the job has already compiled. A failing test's output shows its first
20 lines, the later lines that name a failure or an error, and its last 10. CI uses strict mode so fixture compilation
failures cannot silently reduce test coverage.

For repeated performance runs, use `Scripts/Bench/run_benchmarks.py`. It performs
warmups, validates result markers, measures host wall time, and saves host,
compiler, emulator, environment, and sample metadata to JSON:

```bash
make USE_SDL2=0 USE_THUNK_GL=0
make setup-tests
./Scripts/Bench/run_benchmarks.py --emulator build/release-sdl0-gl0/bifrost-emu \
  --warmups 2 --runs 7 --mode both
```

CoreMark is added to the default benchmark set when `Tests/Unit/coremark.elf` is
available; it can also be selected explicitly with `--bench coremark`. Its
four CRCs are checked. The CoreMark source is not bundled with the repo.

CoreMark-Pro is an optional local suite and is not bundled either. Run
`bash Tools/Fetch/fetch-coremark-pro.sh` to fetch the pinned source and build
the nine AArch64 programs under `build/coremark-pro/bin/` with the bundled musl
toolchain. The build sets `USE_SINGLE_CONTEXT=1` because musl's thread stacks
are too small for `parser-125k`'s recursive XML free. Check a workload with
`./bifrost-emu build/coremark-pro/bin/core.exe -v1 -i1`. Keep results local:
the upstream license has publication rules.

## Adding a test

1. Add a self-checking AArch64 source under `Tests/Unit/` or `Tests/Apps/`.
2. Add its `.elf` path and expected output pattern to the matching array
   in `Scripts/Testing/run_tests.sh`.
3. Build it with `make cross SRC=path/to/test.c OUT=path/to/test.elf`.
4. Run the focused category and relevant JIT/interpreter modes. Keep tests
   bounded; the runner enforces a per-test timeout and kills the process
   group if it hangs.
5. Update this inventory only when category definitions or setup
   requirements change.

A fixture must not depend on the machine that built or runs it. CI builds with the pinned Bootlin toolchain (GCC 13, musl
1.2.5, `fetch-musl-toolchain.sh --bootlin`) under an account that is not UID 1000; a build with `musl.cc`'s GCC 11 and older musl,
run as UID 1000, hid all three of these:

- Inline asm declares every register it writes, `v8`-`v15` included: the compiler keeps values there across the block.
  Check a recorded hash against more than QEMU, since QEMU reproduces the fixture's own mistake.
- `clone()` in musl 1.2.5 refuses `CLONE_THREAD`, `CLONE_SETTLS` and `CLONE_CHILD_CLEARTID` with `EINVAL`, without a
  syscall. Use `svc` for a raw thread.
- `getuid()` is the host account unless `--android-runtime` is on, while Binder's sender UID is 0 without it. Do not
  compare one with the other.
- A check of something the host may lack exits 77, and only for that cause: a missing Vulkan driver, an SDL video driver
  without Vulkan surfaces or a missing window backend skips; a failure on a host that has them still fails. Do not
  require variables such as `SHELL` or `TERM`.

CI's scheduled and manual `make check-all` runs on Ubuntu 24.04 (glibc 2.39, SDL 2.30, a toolchain linking `--as-needed`)
with no display, GPU or sound, so it uses Mesa's software GL and Vulkan. Every fixture it needs is built from git, so a
stray local `.elf` cannot stand in for a missing source. A run here proves little about it: test a clean clone with
Bootlin's toolchain, as a UID other than 1000, on that system. `xwayland_wire` (needs X11 in the rootfs) and
`rw_iperf3_version`/`rw_coreutils_*` are its optional fixtures.


