# Shared runtime and host integration

See [the source map](../../Docs/Development/ARCHITECTURE.md) for subsystem entry points.
`Core/Emulator/` owns startup/lifetime, `Loader/`
ELF/dynamic linking, `Syscalls/` Linux ABI translation, `VFS/` guest paths and
devices, `Android/` Android host integration, and `Graphics/`/`Audio/` host APIs. Guest memory is the CPU core's
(`External/frostjit/Source/System/Memory/`, its [contract](../../External/frostjit/Source/System/Memory/AGENTS.md)).

- Linux semantics are the default for Android guests: syscalls, exec, signals, the VFS and the loader take the same
  path as for glibc and musl guests. An `android_runtime_` branch that changes what the guest sees needs a comment
  giving the Android reason (Bionic, linker64, Binder or framework behaviour, with a source) and a regression test that
  runs under the Android runtime. Merge a branch that has neither back into the shared path.
- Guest environment (`Emulator::build_default_guest_env`): without `BIFROST_ROOT` the guest gets the
  caller's own environment, read from `/proc/self/environ` (libraries linked into the emulator change
  `environ`), minus `LD_*`, `BIFROST_*` and `_`; PATH and HOME default only when missing, PWD names the
  real cwd. A sandbox gets the curated environment (HOME=/root and an allowlist of host variables).
  `test_guest_env.sh` covers both; do not add emulator-internal variables to the guest.
- Preserve the guest/host boundary: guest handles and addresses must round-trip
  through guest memory; host pointers are not valid guest pointers. Keep existing
  bounce/writeback and mapping lifetime contracts.
- Keep file mapping identity, discard/remap semantics, TLS layout, userfaultfd
  state, signal recovery and Binder arena ownership as specified in the scoped guides.
  A source split must preserve file-local callback state and initialization order.
- Per-vCPU state is paid once per guest thread, and a game runs hundreds: do not fill or allocate it eagerly. The
  interpreter's decode cache (`CPU::DecodeCache`) is one lazily mapped, zero-initialized region (empty = zero tag, tags
  hold `~pc`); a copied CPU gets an empty cache. `test_thread_memory.sh` bounds the cost of an idle thread.
  Sparse host-side tables (the decode cache, the guest page-flag mirror) call `host_pages_no_huge()`
  (`Core/HostPagePolicy.hpp`) after mapping; guest storage keeps the host's THP setting.
- `Core/ExclusiveMonitor.hpp` is the one LL/SC monitor (version table); the interpreter,
  the JIT helpers and the native sequences share its protocol, so change them together
  (see the FrostJIT guide).
- `Core/WaitProfile.*` (`BIFROST_PROF`'s per-thread waiting report) counts guest syscalls with a `WaitTimer` at the top of
  `Emulator::syscall` and in the JIT's thunk fast path (`Emulator::thunk_syscall`), which bypasses it. A new path that runs guest
  syscalls without `Emulator::syscall` needs its own timer, or its time shows as unaccounted. A call of a second or more on a thread
  that is busy (5% CPU) also prints a `[stall]` line: five per call site (keyed by the thread's record, not its reusable tid),
  then counted in the report's `repeated stalls` lines. Its table, name, caller and descriptor lookups
  (`wait_prof_set_describers`) are try-locked and retried for at most 50 ms, never waited for (a fork child may inherit a lock
  held); a busy or full site table prints a few lines and no more. A descriptor is named through the `FdTable` node
  (`describe_fd_node` in `Core/Emulator/ElfLoading.cpp`), never by treating a guest fd number as a host fd.
  `compile_entry` adds each translation's time by part (`TranslationTimes`, `wait_prof_note_translation`; timed under `BIFROST_PROF` and during a
  profile). This report shows its wait for the compiler and the sum of the rest, `FrameTrace` every part (`kTranslationNames`). `test_wait_profile` and `test_wait_stall` cover it.
- `Core/FrameTrace.*` explains the frames of a profile (Shift and F9; a plain benchmark starts none of this): which thread, and what it did, each one was held up by. A
  `frame_trace::Call` stands beside every `WaitTimer`, so a new path that runs guest syscalls needs both. Waits, wakes and
  translations go into a ring of the thread's own; only its collector thread reads them and walks a frame back from its present
  (`detail::explain`). A wake is a futex call that woke somebody, seen from its arguments and result: a wait that ended through an
  eventfd, a pipe, Binder, another process or a thread's exit shows as that thread's waiting, and the walk goes no further. It reads
  no guest memory, costs a flag test while nothing records, and `fork_guest`'s child calls `frame_trace::fork_child`.
  `BIFROST_BENCHMARK_START=1` (`asgard start --profile`) begins a profile in `load_initial_elf`. `first_picture` closes its start, which is reported
  apart (`held_up.start`) and never counts as a frame. Before a thread existed the walk goes on with its maker (`frame_trace::started` in `spawn_thread`).
  `Tests/Unit/window_stats_frames.cpp` covers it.
- `Core/CpuProfile.*` says which code a profile's CPU time went to. `CpuSampler` has the kernel sample every thread of this process
  (`perf_event_open`, user side, task clock); above `perf_event_paranoid` 2 it is refused and the recording says so. Samples stay host
  addresses until the end, because listing the translated blocks (`frost_blocks`) holds the JIT's table. `~Emulator` ends a profile
  and clears `set_guest_code`: the window can outlive the emulator at exit. `FunctionNames` gives a name only to an address inside that
  function, else its start from `.eh_frame_hdr`; never name by the nearest symbol, since Unity's libraries have almost none. It reads
  tables, not files, as those libraries reach 500 MB. `Tests/Unit/window_stats_cpu.cpp` covers it.
- `Core/GuestIdentity.hpp` is the one definition of the kernel identity the guest sees (`uname` nodename, release, version):
  `uname` and the /proc files that repeat it use it, so they cannot disagree. The Android DNS service answers the nodename itself
  (`DnsProxy.GUEST_HOSTNAME`) and `Scripts/Setup/setup-rootfs.sh` writes it to `/etc/hostname`; a name change needs all three, and
  `test_android_package.py` compares them. `test_uname_consistency` covers the rest.
- `Core/TracyProfile.*` is the optional Tracy backend (`BIFROST_PROF=tracy[:TARGET]`, `make USE_TRACY=1`). Instrument with its
  `BIFROST_ZONE*`, `BIFROST_INSTANT` and `BIFROST_FRAME` macros and include only `TracyProfile.hpp`, never Tracy's headers: without
  `USE_TRACY` the macros are empty. Tracy is built without its crash handler (`TRACY_NO_CRASH_HANDLER`), because guest fault
  recovery depends on the host SIGSEGV handler; it starts only through `tracy_consider_process`; and `fork_guest`'s child calls
  `tracy_fork_child`, since the profiler's threads exist only in the parent. The sources are fetched and pinned by
  `Tools/Fetch/fetch-tracy.sh` (never committed); a new version needs the script, `Docs/Development/PROFILING.md` and a re-check with Tracy's `capture`
  and `csvexport`, and the viewer must match it. `test_tracy_profile` covers the option, not the timeline's content.
- Use a JIT through `FrostJIT/Runtime/Host/EmulatorBridge.hpp`, never `FrostJIT/Compiler/FrostJIT.hpp` (private to the JIT; see the
  FrostJIT guide).
- Private `*Internal.hpp` headers stay within their subsystem. Public embedding
  interfaces are under `Include/Bifrost/` and `Source/System/API/`.
- Android guest shims/services live in `Guest/Android/` (see the Android guide
  for its subfolders); adapter provisioning
  reads the audio registry in `Audio/AudioThunk/AudioThunk.cpp`. When moving registry
  definitions, update `Tools/Android/build-android-adapters.py` too.
- Validate both engines and the affected host/guest boundary. Android AAudio and
  OpenSL ES need the managed Bionic tests, not just host audio checks.
  Display tests need GPU access; smoke frames do not establish game playability.

- `Core/NativeLibc.*` is the registry of the guest's `memcpy`/`memmove`/`memset` entry points and their host-native
  implementation (the JIT hook is in the FrostJIT guide). `run` writes nothing until `Memory::guest_to_host_ptr` has proven
  every range accessible, declines an overlapping `memcpy`, and returns true only when the guest routine's `ret` is already
  reflected in `x0` and `pc`. `execve` clears the registry before the new image loads (a stale entry would turn unrelated
  code into a `memset`); entries come from the native `DynamicLinker`, from an unstripped static executable's `.symtab` and,
  for a libc the guest's own linker maps (Bionic), from `Memory`'s exec-map hook, which verifies the live bytes against the
  file before recording. A new source of entries must record the implementation's address, not an ifunc resolver's, and must
  verify what it records.
- Bionic's `pthread_mutex_lock` and `pthread_mutex_unlock` are in the same registry; FrostJIT emits their simple case itself. `kMutexBuilds` in
  `NativeLibc.cpp` lists the builds of Bionic whose code was read, by a hash that ignores link-time addresses, and any other runs its own code.
  A new system image or a new `android-bionic-time` build can bring another: `Scripts/Android/test_android_native_mutex.sh` fails then, and `--verbose`
  prints `native mutexes: off` with the hashes to add once both functions have been compared with `libc/bionic/pthread_mutex.cpp`.
  An entry counts only while the first 32 bytes are unchanged in guest memory. `BIFROST_NO_NATIVE_MUTEX=1` leaves the two out.
- Bionic's `sincosf` (`libm.so`) is there under the same rules: `kSinCosBuilds`, and the library must hold the constants `kBionicSinCos`. A build is
  added only after comparing which of its operations are fused with `NativeSinCos.cpp`, and with `Scripts/Android/test_android_native_sincosf.sh`
  (`ALL=1` tries every angle). `--verbose` prints the hash of an unknown one.
- `Core/Inflate/` is the host-native `inflate()` for Android's `libz.so` (unpacking only; `deflate` stays the guest's). It works in
  place on the guest's own `inflate_state`, so the vendored source (`ThirdParty/zlib`) must keep Android's layout: `on_exec_mapping`
  accepts a `libz.so` only if its version, its state size (9080 bytes, read from `inflateInit2_`), its fixed tables and its messages
  match, and the static asserts tie the host side to the same size. A system image with another zlib runs its own code until both
  sides are updated. Every return to the guest must leave the state complete with guest pointers in it, because the guest's code may
  continue the stream. `BIFROST_NO_NATIVE_LIBC=1` turns it off with the memory routines; `--verbose` prints its calls and bytes.
  `FastLoop.cpp` may not write past a match's end or keep more than seven bits. `Core/MappedElf.*` reads the mapped libraries for both.
  Run `Scripts/Android/test_android_native_inflate.sh` after a change here.

## Scoped contracts

- [Loader](Loader/AGENTS.md): ELF identity, library selection and thread TLS.
- [Graphics](Graphics/AGENTS.md): trampolines, guest handles and mapped buffers.
- [Audio](Audio/AGENTS.md): callback ownership and Bionic adapter wiring.
- [Android](Android/AGENTS.md): Binder, loopers, surfaces and service contracts.
- [Syscalls](Syscalls/AGENTS.md): process exit, ABI argument translation and signals.
- [VFS](VFS/AGENTS.md): host confinement and synthetic device/proc/sys views.

`Emulator::group_exit` stops every guest CPU, wakes blocking operations and
preserves the requested exit status. The end of a process waits for no thread
longer than `EXIT_GRACE` (1 s, `Threads.cpp`; SDL threads 3 s): one inside a host library's own
wait ignores the kick, and joining it without a limit left a quit app's window open for good. A
stuck thread is abandoned and `run()` leaves through `quick_exit`; when main is the stuck one, the worker that ends the
process does. Only `execve` waits without a limit. A new join on this path needs the same limit
(`test_dyn_sdl_exit` `pthread` and `main`). Fatal signals go through
`Emulator::signal_exit`. SIGKILL is not cooperative: it flushes stdio and
quick-exits (terminal restore via `at_quick_exit`). After every exit handler,
`Emulator::exit_by_guest_signal` (registered first in `main`) makes the host
process die by the guest's fatal signal, so parents see a signal death;
`run()` keeps returning 128+n. Disable host core dumps only at that final
handoff, not during guest execution or on genuine emulator crashes. A piped
core collector ignores `RLIMIT_CORE` and can keep the child from being reaped.
Crash handling must use the shared reporter and terminate coherently; a worker
failure must not leave the main CPU running.
Every guest run loop (main, worker and SDL threads) turns a synchronous fault
(`UnmappedMemory`, `DecodeError`) into `force_signal` inside the loop: when a
guest handler frame is set up the thread keeps running; only an unhandled
fault ends it.

`rt_sigaction` may query SIGKILL/SIGSTOP; only installing a new disposition
is forbidden. After host fork, private futex queues start empty and copied host
waiter objects must not be destroyed. `Emulator::fork_guest` must hold every lock the child, or the guest code it
runs, uses (comm table, futex shards, thread lists, guest descriptor table, POSIX timers, JIT list, guest memory index) across the host
`fork()`, taken all-or-none so no lock is waited for while another is held. Several guest threads can be in
`fork_guest` at once (Bionic's and musl's `vfork` skip libc's atfork lock, and libcore's `Runtime.exec` uses vfork):
`GuestDebugger::before_fork` takes its fork lock before it touches per-process state, and anything added ahead of
that lock must be safe for concurrent forks (`make test-guest-debugger-before-fork`). Plain mutexes are then unlocked in the
child, but a read/write lock copies its queue of waiting writers and must be re-initialized there
(`Memory::reset_mutex_in_fork_child`); the JIT's locks join the set and the child keeps the JIT (see the FrostJIT
guide), falling back to the interpreter when they cannot be taken. Add any new process-wide lock that
guest syscalls take to that set, or only try-lock it and do the work uncached when it is busy (the `/proc/self/maps` caches). The exclusive monitor's bucket spinlocks are too many to take: the child clears any it
copied held (`ExclusiveMonitor::unlock_all_in_fork_child`). `test_fork_lock_contention` and `test_fork_exec_memory` cover it. A real host-fork child's process-ending exit (`exit_group`, `exit` from its only thread, or a
fatal signal or unhandled fault, ended in `thread_entry`; `test_fork_fatal_exit`) uses kernel termination without host resource teardown; track that ownership
separately from `CPU::is_fork_process`, which Binder-realm apps also use for PID
identity. The parent's display/audio connections must survive child exit.
