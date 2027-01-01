# Linux syscall translation

- `SyscallNames.cpp` is the one table of AArch64 syscall names (statistics, crash lines, the Tracy timeline,
  `BIFROST_SYSCALL_TRACE`), generated from the kernel's `<asm-generic/unistd.h>`: a name goes with its AArch64 number, never an
  x86-64 or remembered one. `TRACED_SYSCALLS` in `Syscalls.cpp` only picks the calls the trace prints in full and the argument
  that holds each one's path: x1 for the `*at` calls, x0 for `chdir` and `execve`. The switches live in `DebugFlags`.
  `test_syscall_names` checks the table against the header and the trace by a guest, execve's and openat's paths included.
- Decode the AArch64 ABI's actual slots, widths, signed values, structures and
  errno rules. Read only the arguments the raw syscall defines: e.g. raw
  `faccessat` and `fchmodat` take three, so x3 is caller garbage (the flags
  forms are `faccessat2`/`fchmodat2`). Translate every guest dirfd through the
  FdTable before a host call. Compare the concrete failing syscall with the native kernel or
  a trusted reference before adding compatibility behavior.
- Preserve Linux fd/poll/epoll ownership and timeout semantics. A ready socket
  must not lose readiness when translating guest event structures or masks. A failed host call returns `-errno`, never
  its `-1` (the guest reads EPERM). A wait (`ppoll`, `pselect6`) interrupted by a signal that no guest handler takes
  keeps waiting for the rest of its timeout; it returns EINTR only after a handler ran. `pselect6`'s timeout is a
  timespec. `test_poll_signals` covers both waits.
- `spawn_thread` writes `CLONE_PARENT_SETTID` and `CLONE_CHILD_SETTID` before the child can run, as the kernel does: a new
  thread reads its own tid at once (musl's `__tl_lock` misreads tid 0), and the word may lie in memory a later thread reuses.
- Thread `exit` writes only `clear_child_tid`, as the kernel's `mm_release` does, and that is the last guest write of the
  thread: a joiner wakes on it, frees the stack and TLS, and another thread may reuse them at once. `munmap` drops
  `clear_child_tid` when a thread frees its page. `test_thread_exit_unmapped_tls` covers both.
- `mmap` starts a file-backed range read/write to fill it and applies the requested permissions afterwards. Anonymous memory gets them
  from the start (`initial_prot`), so a `PROT_NONE` reservation never visits its pages.
- `munmap` returns its range to the allocator before it drops the JIT translations, so a racing `mmap` can be handed an
  address whose old code is still translated; a file mapping runs without cache maintenance. Non-fixed and
  `MAP_FIXED_NOREPLACE` `mmap` therefore invalidate their range before returning. `jit_unmap_reuse_race` covers it.
- Make every host call that can wait through `blocking_syscall` (`Core/BlockingSyscall.hpp`), never through libc: a signal that
  arrives between the guest's last check and the kernel's wait is then not slept through. Linux starts a call with a signal
  pending and ends it only where it would wait, so the call is made all the same, with a timer that kicks the thread until it
  returns: a file write or a read with data at hand never sees EINTR. A mask handed to such a call must leave the kick
  unblocked (`Emulator::unblock_host_wakeup`).
  `drain_host_signals` opens the window (`begin_signal_check`); the forwarding and kick handlers close it. A signal the kernel
  gives to a helper thread of a driver is passed on by kicking the main guest thread. That can be late (`waitpid` returned before its SIGCHLD
  was pending), so block every signal in a helper thread of our own. A private futex wait is a
  condition variable, which no signal wakes: the process's first thread looks for one every 100 ms (`signal_since_check`). FIFO `open`, Binder and
  `rt_sigsuspend` still have the gap. `test_process_groups` covers it with 180 unsynchronized kills.
- `HostSignalQueue` holds what the host sent until a guest thread takes it. An ordinary signal has a place of its own and waits there once, as
  on Linux, so a stream of one can't push out another; only a real-time signal can find no room. `fork_guest` blocks signals around
  the fork and empties the child's copy. A loop that polls the kernel (`wait4` and `waitid` do in a process that has forked, to ask the
  debugger as well) never gets EINTR from it: test `signal_since_check` and sleep through `blocking_syscall`. `test_child_wait_signals` covers these.
- Whether a private futex wait was woken is `FutexSlot::wakes`, never the result of `cv.wait_until`: that says timeout for a wake that arrives
  once the time is up, and the wake is lost (`pthread_join` slept forever at a 100 ms look). Wake through `FutexSlot::wake` or `wake_all`,
  under the slot's lock, not through `cv`. The last two checks of `test_futex_timed` aim wakes at the look and at a deadline.
- A host call's answer can be larger than the guest's buffer (`MSG_TRUNC`, an attribute's size asked with size 0). Copy the smaller of
  the two. A `readv` is one host read, scattered afterwards: one read per buffer waits, or fails, with data already in hand.
- `test_syscall_sequences.sh` compares random call sequences with the host kernel in the JIT, the interpreter and a `BIFROST_ROOT`. After
  changing a file, memory, event or signal call, run it with other seeds too: `test_syscall_sequences.sh 1000 1100 500`. Leave crash dumps off.
- `linux_stress.py` (programs in `Tests/Stress/`) does the same for processes, descriptors, nested signals and threads, also as an
  Android app's process, and cuts a difference down to the calls it needs. After a change here, in signals, memory, the VFS or locks, run
  `python3 Scripts/Testing/linux_stress.py --seed N --minutes 1`. Reproduce a new kind of bug as a step there (or as a small program of
  its own) before starting a game for it.
- `ppoll`, `pselect6`, `epoll_pwait`, `epoll_pwait2` and `rt_sigsuspend` put their mask in force through `WaitMask`
  (`Process/WaitMask.hpp`). A handler that ends the wait runs under that mask plus its `sa_mask`, and its return restores the old one.
- An epoll watch belongs to an open file and a descriptor number, so two copies of one descriptor can both be watched:
  `epoll_control` gives the second one a host descriptor of its own (`Node::epoll_watches`).
- Queued real-time signals are limited by `CPU::pending_limit()` (RLIMIT_SIGPENDING), not by a number of ours; a full queue is EAGAIN.
- Copy to and from a guest buffer that is partly bad up to where it ends (`Memory::usable_bytes`). `read`, `write`, `pread` and `pwrite` do.
- An EINTR with no guest handler is not the guest's to see: Linux waits on. The dispatcher issues reads, writes, socket calls and
  locks again (`restart_unless_signalled`); child waits loop; calls with a timeout loop for the rest of it (`ppoll`,
  `pselect6`, `epoll_pwait`, the sleeps). Such a loop must leave when `Emulator::handle_eintr` returns true, which it also
  does for a CPU told to stop, before the call or by a default-fatal signal it just drained: otherwise the thread swallows
  group_exit's kick, or sleeps on after its SIGTERM. `test_exit_waits` (and its `worker` form) covers the first.
- `restarts_after_handler` (`Core/Signals.cpp`) is the one list of calls that the dispatcher restarts after a handler with
  `SA_RESTART`, by signal(7): reads, writes, socket calls without a timeout, `flock`, `splice` and its kin, and a FIFO `openat`. A new
  call that ends with ERESTARTSYS in the kernel goes there. Child waits, `fcntl` locks, signalfd reads and futex waits
  without a timeout call `handle_restartable_eintr` where they wait. `poll`, `select`, `epoll_pwait`, the sleeps and anything
  with a timeout return EINTR whatever the flag. Only a caught `SA_RESTART` handler saves the SVC address and its original X0
  in the guest context. The handler can edit it or leave with `siglongjmp`; do not keep a restart flag across guest
  execution, and leave partial I/O alone. `test_sig_restart` (it runs on a Linux host too) and `test_signalfd` cover
  these boundaries.
- `exit_group` uses Emulator::group_exit, waking blocked CPUs and preserving
  the successful exit code through native JIT callers. kill/tkill/tgkill
  default-fatal signals use Emulator::signal_exit, never `group_exit(128+n)`
  directly. Signal delivery uses
  the shared reporter/recovery path, not uncaught worker exceptions.
  Synchronous faults and traps (memory faults, SIGILL, BRK's SIGTRAP, a bad
  sigreturn frame) use `force_signal`, which reverts a blocked or ignored
  signal to SIG_DFL; only asynchronous kill/tgkill/queued signals use
  `deliver_signal` directly.
  The alternate stack is in use when SP is inside it (`SignalTable::on_altstack`, Linux `on_sig_stack`), never from
  a marker set at delivery: a handler left by `siglongjmp` never runs `rt_sigreturn`. `sigaltstack()` and a frame's
  `uc_stack.ss_flags` come from `altstack_flags`; `test_sigaltstack` covers it.
  `AT_HWCAP` is the core's `frost::linux_hwcap()` at startup and in `execve`, and `/proc/cpuinfo` lists the same features;
  `test_cpu_features` compares both with the ID register.
  `execve` discards the old image's pages (`madvise_dontneed`, then `untrack_allocation`); never write zeros through
  them: a fork child shares them copy-on-write with its parent and the write copies every page.
  A real host-fork child's `exit_group` instead uses host `_exit`: copied host
  waiter/display resources must not be torn down. Use Emulator's fork ownership
  flag, not the CPU's host-PID identity flag (also set for Binder-realm apps).
- Credentials have one source, `Yggdrasil::process_uid()`/`process_gid()`: the host account in a plain run, the fixed
  Android identity under `--android-runtime`. `getuid`, `getresuid`, `AT_UID`, `/proc/self/status`, `getgroups` and
  `capget` must agree, and an unprivileged guest has no capabilities (`test_identity` in `test_compat_syscalls`, checked
  against the kernel through QEMU). Binder's sender UID is separate: see the Binder guide. `--android-zygote` starts
  at uid/gid 0 without capabilities; the set*id calls let it drop once, group first, to one app or isolated ID
  (`Yggdrasil::zygote_unspecialized`), as `SpecializeCommon` does, and every other Android process keeps EPERM.
  `PR_SET_PDEATHSIG` reaches the host in a real host-fork child (its guest parent is its host parent) and is ignored
  elsewhere; `test_asgard.py` covers both in its Zygote cases.
- Process identity comes from `Yggdrasil::process_ids()`: the host process's own, for a plain run as for its forked children
  and Binder-broker apps, so a number saved before a fork means the same after it (a lock's owner, `getppid`, a group).
  The program the emulator starts sees parent 1, not the user's shell.
  The PID-1 model remains only for an embedder that never calls `set_self_pid`. getpid/getppid/getpgid/getsid, `kill` and
  `/proc/self/{stat,status}` must agree with it; a leader's TID equals its PID, including after execve.
- Process groups and sessions of Linux programs are the host's (`setpgid`, `setsid`, `TIOCSPGRP`), but only guest processes may
  be named: the host's group also holds the shell or script that started the emulator, and `kill(-1)` would reach the user's
  desktop. Ask `GuestDebugger::group_members`/`is_guest_process` and signal members one by one; never pass a negative or zero
  pid to the host. A parent registers its child during the fork (`fork_return`), before anyone can look for it. The Android
  runtime keeps its fixed answers (setpgid 0, setsid EPERM, group kills are "self"): its supervisor ends an app by its group.
  `test_process_groups` covers it.
- A guest thread's id is the kernel's id of its host thread (`ParkedThread` in `Core/Threads.cpp` starts the host thread first and holds it until
  the guest thread is set up). Never number threads per process: a lock in shared memory names its owner by this id, and tgkill, tkill,
  ptrace and the scheduling calls name threads of other processes by it. A CPU that runs callbacks on a host library's thread gets
  an id above the kernel's range (`new_callback_tid`). A signal that another process sends to one thread keeps its target through
  `HostSignalQueue` (`HostSignal::thread`).
- Robust locks are in `Core/RobustList.cpp`. A thread that ends by exit, a fatal signal, exec or its caller's exit_group walks its own list. A
  process that is killed, or ends while other threads hold locks, can't: a waiter on a shared word that names a thread of the fork family with
  a robust list (`GuestDebugger::robust_owner`) looks every 50 ms whether that process is gone, and marks the lock FUTEX_OWNER_DIED itself.
  Until somebody waits, `trylock` on such a lock still says EBUSY; Linux says EOWNERDEAD at once. An owner outside the fork family isn't
  recognised. Not done: priority-inheritance futexes (ENOSYS), get_robust_list of another process (EPERM). `test_shared_locks` covers it and
  also builds natively: check a new expectation on the host first.
- A ptrace stop rings the futex words of the threads that wait for it (`Task::bell`, `Task::events`), and `Shared::epoch` only serves waits
  that name no task. The host kernel reports only the end of a child process, so the end of a traced thread, or of a process that isn't the
  tracer's child, comes from the shared table. Not done: PTRACE_SYSCALL, the fork, clone, exec and exit event options (EINVAL),
  PTRACE_LISTEN, stopping a process's other threads in a group stop. `test_ptrace` also builds natively.
- Scheduling calls, `setpriority` and `ioprio_*` of Linux programs go to the host kernel for the named guest threads
  (`GuestDebugger::host_thread(s)`), never for a host group or user. A CPU mask is remembered per thread but not enforced: the
  guest's CPUs aren't the host's. Android apps are told yes to everything (`android_scheduling`): a phone grants them priorities a
  desktop user can't, and a refusal is a Java exception.
- Never answer "ok" for something that isn't done. Refuse it as Linux 6.5 (the kernel `uname` names) refuses an ordinary user,
  or with ENOSYS if it lacks the call (`mseal`, protection keys on arm64). `test_honest_answers` covers the calls this was wrong for. Still
  accepted without effect: NUMA policy, MADV_DONTFORK, MCL_FUTURE and the guest's RLIMIT_FSIZE.
- Every path argument is checked once, before the dispatch (`path_arguments_error`): add a new path call to its table.
- A guest descriptor that isn't open is EBADF. Never fall back to the number itself: it would name one of the emulator's own.
- Guest forks are registered in `GuestChildren.cpp`. Explicit `SIGCHLD` ignore and
  `SA_NOCLDWAIT` discard statuses for those children, never for native host subprocesses.
  Default disposition keeps statuses waitable. `SA_NOCLDWAIT` still delivers the child
  notification with the real PID, exit status and code. The scoped registry is reset after fork.
- `signalfd4` reads the same task and shared pending sets as `rt_sigtimedwait`. Its pipe
  is readiness only, not another signal queue. A child after fork uses a new wake pipe; a descriptor
  watched by several tasks can wake a peer that cannot consume another task's directed signal.
  The descriptor wait paths bound their internal sleep and recheck the
  guest queue; a host signal may interrupt another thread or arrive just before sleeping.
  Ordinary duplicate signals coalesce; the bounded realtime pending queue
  keeps separate payloads in order. Host SIGINFO provides the sender's PID.
- Host-forwarded signals and `kill` of the own process are process-directed:
  route them through `Emulator::send_process_signal` (Linux
  `complete_signal`), never to whichever thread drained them. A signal every
  thread blocks stays in the process-wide set, which `rt_sigtimedwait`,
  `rt_sigpending`, unblocking and pending delivery also consult; ART's
  SIGQUIT thread dump depends on it. tkill/tgkill stay thread-directed.
- `execve` lives in `Process/Exec.cpp`. It reads `envp` (a NULL one is empty; the new image gets exactly
  that), follows `#!` interpreters (four levels, `[interp, arg, script, args]`), returns ENOENT, EACCES
  (directory or no execute permission, checked through the opened descriptor) and ENOEXEC, closes
  `FD_CLOEXEC` descriptors at the point of no return, records the real file for `/proc/self/exe`, and
  gives AT_RANDOM real entropy. Targets are opened through the VFS, never the raw host path
  (`/proc/self/exe` would be the emulator binary). A foreign ELF (a host `/bin/ls`) is stood in for by
  the running program only when that is a multi-call binary (`program_is_multicall`: BusyBox, toybox)
  and the file exists: a missing file must stay ENOENT, or `execvp` over a `PATH` re-runs the current
  program as the missing name (an exec loop). Android loads Bionic's confined `linker64` for the new image;
  it validates the main ELF and its interpreter before teardown (bad image ENOEXEC, missing interpreter its
  errno, malformed or non-Bionic interpreter ELIBBAD), and shares executable recording, brk discard and the
  JIT restart with Linux. Only data top-byte-ignore stays on for Android, because Bionic's `linker64` uses
  tagged data pointers. `test_execve`, `android_execve_errors` and `android_noninterp_exec` cover it. When the image about to run is toybox and its `sh` is
  called `sh -c -- command` (glibc's `system` and `popen`), `drop_dashdash_for_toybox_sh` removes the `--`:
  toybox's `sh` takes the word after `-c` as the command, so it ran `--` and every command returned 127. No other
  shell is touched. `test_dyn_system` covers it (glibc dynamic, needs the rootfs `/bin/sh`).
- `clone`/`clone3` with CLONE_VFORK and without CLONE_THREAD (glibc `vfork`, both libcs' `posix_spawn`,
  hence `system` and `popen`) run as a copy-on-write fork on the caller's stack (`clone_is_vfork`): the
  parent is not suspended and does not see the child's writes. Other CLONE_VM-without-THREAD processes
  stay ENOSYS. `test_posix_spawn` covers it.
- Resource limits live in `Emulator::get_rlimit/set_rlimit` (`ResourceLimits.cpp`): seeded from the host,
  per process, changed only in that table, never on the host. RLIMIT_NOFILE is enforced by `FdTable`
  (EMFILE; EBADF for a `dup2` target, EINVAL for an `F_DUPFD` minimum). `kill(pid, 0)` asks the host for any pid but the caller's own (ESRCH/EPERM).
  `test_rlimit` and `test_signal_semantics` cover them.
- fcntl owner, signal and lease state (`F_SETOWN`/`F_SETSIG`/`F_SETLEASE`, `Node::async_owner`/`async_sig`/`lease`) belongs
  to the open file description, so dup()ed descriptors share it. Nothing is delivered and leases are never broken: do not
  forward these commands to the host fd, whose lease break would raise SIGIO against the emulator itself.
- Record locks (`F_SETLK`) and open file description locks (`F_OFD_*`) are the host's. The host drops a process's record locks
  when it closes any descriptor of the file, so `FdTable` does the same for a dup()ed guest descriptor that shares a host one
  (`drop_record_locks`), and keeps the descriptor `Memory` holds for a mapped file until the guest closes the file
  (`close_mapped_file`): `munmap` must not cost SQLite its locks. A game can collect many of them, so they are found by device and
  inode, without a host call for each: every guest `close` looks there. `test_file_locks` covers both.
  `test_fcntl_owner` covers it (the `emu` argument selects the pre-6.15 procfs lease behaviour).
- Anonymous MAP_SHARED memory is a memfd that `mmap` makes and maps like a guest file, so forked children share it; above 4 GiB it
  stays private. `/proc/self/maps` shows the memfd's name, not Linux's `/dev/zero (deleted)`. `test_shared_anonymous` covers it.
- `close_range` ends are unsigned (`~0U` is usual). CLOSE_RANGE_UNSHARE is ENOMEM with more than one thread: they share one table.
- FD_CLOEXEC is per guest descriptor (`FdTable::set_cloexec`): set it wherever a creating call takes
  O_CLOEXEC-style flags, never forward F_SETFD to the shared host fd.
- A syscall that delivers a signal to its own caller (`kill` of self, `tgkill`, `tkill`)
  builds the handler frame inside the syscall: the frame saves x0 as the result and loads
  x0 = signo. Write the result (`ret_host(0)`) BEFORE `deliver_signal` / `send_process_signal`
  and never touch x0 afterwards, or the handler sees signal 0 and the call returns its first
  argument. `test_signal_semantics` (`test_self_signal`) covers it.
- `rt_sigqueueinfo` (process-directed) and `rt_tgsigqueueinfo` (thread-directed) follow Linux `kernel/signal.c`: si_signo
  is forced to the signal, a kernel-reserved code (`si_code >= 0` or `SI_TKILL`) is EPERM unless the target id is the
  caller's own tid, and the caller's siginfo bytes 0..31 travel with the signal (`PendingSig::caller_siginfo`, also kept in
  the process-wide set beside its bit, under `threads_mu_`). Another process gets it through the host syscall and sees
  SI_USER. A queued signal is delivered as soon as `rt_sigreturn`, `rt_sigprocmask` or `rt_sigsuspend` unblocks it
  (`deliver_unblocked_pending`): Crashpad and Bionic's `abort()` re-raise to their own thread from inside a handler, and
  the signal must reach the restored handler before the faulting instruction runs again. `test_sigqueueinfo` covers it.
- The target CPU can skip a pending queue lock only if its acquire reads show the queue is empty. Producers must
  publish the tail with release ordering, and the process-wide pending check must still run.
- A pending signal counts as delivered only when `deliver_signal` pushed a handler frame (`deliver_pending_signals`,
  `drain_*`, `handle_eintr`); an ignored one is consumed and `rt_sigsuspend` / `rt_sigtimedwait` keep waiting, as Linux
  does. Returning early left the temporary mask in place and `sigsuspend_active` set, so the next frame saved that stale
  mask; with SIGSEGV in it, the thread's next fault took the forced default and ended the app. `test_signal_semantics`
  (`test_sigsuspend_ignored`) covers it.
- A signal that a sigaction makes ignored is dropped from every queue (`discard_pending_signal`), and queues hand out the lowest
  number first (`CPU::pop_pending`). Several at once still run one handler after the other; Linux stacks their frames, so the last runs first.
- POSIX timers (107-111) are `GuestTimers` (`Core/Emulator/`): one host timerfd per timer, so arming, absolute times,
  intervals and expiry counts are the kernel's, and a service thread queues each expiry (`Emulator::send_timer_signal`).
  A timer keeps one signal queued; later expiries raise its overrun. A forked child inherits none and `execve` destroys
  them. CPU-time clocks return ENOTSUP. A signal every thread blocks goes to the process-wide set, whose slot keeps
  the timer id, value and overrun; a later expiry of that timer raises the overrun. `test_posix_timers` passes on a
  native kernel too; qemu-aarch64 is not a reference (it rewrites ids).
- `rt_sigtimedwait` really blocks for its requested bounded wait; futex requeue
  reads its count from the correct ABI slot. Preserve the relevant regressions.
- A futex word in a writable MAP_SHARED file mapping (`Memory::shared_futex_word`:
  memfd, ashmem, files, shared anonymous memory) waits, wakes and requeues through the host futex on its
  host address, so another mapping of the page, in this or another process,
  reaches the same waiters (AudioTrack's control block). Other words keep the
  in-process table keyed by guest address. A host wait interrupted by a signal
  returns EINTR if `handle_eintr` delivered a handler, else waits on: a 0 says "woken", and some callers believe it.
  `futex_shared_memfd` covers it. `BIFROST_NO_SHARED_FUTEX=1` (DebugFlags) switches the
  shared path off, to A/B a suspected futex problem on the same build.
- A private wake need not allocate a slot when the key is absent under the shard lock and there are no private
  host waiters. Never skip locking an existing slot or erase one when its waiter count drops to zero: a waiter
  may be between lookup and its under-lock word recheck. Trace mode retains the full path.
- With no other guest thread alive, a timed wait on a private word is a private host futex wait too: the in-process
  condition variable sleeps through forwarded host signals. A host thread running guest code (audio callback, SDL event
  filter) is not counted in `alive_threads_`, so `FUTEX_WAKE`, `WAKE_BITSET` and requeue forward the wake to the host
  futex while `private_host_waiters_` is nonzero (a requeue wakes such a waiter instead of moving it). A new path that
  wakes guest waiters while no guest thread is alive must do the same. An untimed wait with no other thread alive still
  returns 0 without blocking. `test_futex_timed` covers the lone thread's timed waits; the forwarding has no test.
- JIT invalidation calls name their `CodeInvalidation` reason. Only cache
  maintenance and mprotect may keep translations with unchanged bytes;
  mapping replacement, unmap, remap and discard always retire them.
- Memory operations retain alias/file identity and userfaultfd registration;
  TLS allocation stays consistent with the loader's layout. Follow those scoped
  guides when changing their syscall entry points.
- Tagged addresses: `PR_SET/GET_TAGGED_ADDR_CTRL` are for Linux guests only. Under `--android-runtime` they stay EINVAL, because success makes
  Bionic tag every heap pointer (`android_bionic_bootstrap` checks). The ABI flag is per thread (`CPU::tagged_addr_abi`: inherited, cleared by
  execve); data TBI is process-wide, never switched off by the prctl, and cleared by a Linux execve. `munmap`, `mremap`'s old address,
  `mprotect`, `msync` and `madvise` untag at the top of `syscall_mem` (`Memory::untagged_address`); a new memory-management call that uses its
  address as a number must too. A private futex stays keyed by the address as passed (kernel `get_futex_key`; qemu-aarch64 strips it and is no
  reference there). `test_prctl` covers it.
- Compatibility families belong in `Compatibility.cpp`; unsupported semantics
  should fail deliberately rather than returning guessed successful values.
- Each family handler (`Files/`, `Process/`, `HostCalls/`, ...; see the source
  map) owns a disjoint set of syscall numbers. Add a case to the family that owns
  that kind of operation and never duplicate a number in another handler: an
  earlier handler would silently shadow it. Bifrost-private calls (>= 0x1000)
  belong in `HostCalls/`. Families outside the `Emulator` friend list use its
  public accessors.

- Android execve enters the confined Bionic interpreter with fresh vDSO/auxv and reset TLS; never reuse the previous vDSO address or relocate the executable before linker64.
