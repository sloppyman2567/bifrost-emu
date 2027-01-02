# Guest filesystem and devices

- BIFROST_ROOT confinement applies after resolving symlinks and dirfds, not only
  lexical `..` cleanup. Preserve the secure host-path resolution used by open,
  stat, access, readlink and mutation paths; do not replace it with string-prefix
  checks or host realpath followed by an unprotected open.
- A path below `/proc` or `/dev` is the host's: it goes through `contained_path` (HostPaths.cpp), which walks `..` and procfs's links to folders
  itself, and a device through `open_device`, which no link leaves. `path_confined` is true for them too. Never open a guest's string with a raw
  host call, not even one that starts with `/dev/`: `/dev/pts/../..` was a way out. `/proc/self/fd/N` names the guest's descriptor.
- An Android guest (`Yggdrasil::android_guest`) gets the device nodes listed in `contained_path`, sockets in its root (`SocketAddress.hpp`), signals
  to processes of its root (`may_signal`) and the thunk families in `allowed_for_guest`. A new feature that needs more goes through the host side of
  Bifrost, not through a wider list. `Scripts/Testing/test_guest_confinement.sh` covers all of it.
- `open_parent` strips trailing slashes (`ParentDir::trailing_slash` records it) and
  treats "/" as the root itself (base "."); a direct child of "/" has parent "/", never "".
  Where Linux says `x/` must be a directory the caller enforces it (unlink, rename: ENOTDIR;
  symlink, link, mknod: ENOENT). BusyBox `mkdir -p` creates `a/` and then `a/b/`. Covered by
  `test_path_syscalls`.
- A path syscall must never hand a remapped path to a host call that resolves
  it: `remap_path` is lexical only and host symlinks would escape. Name-level
  operations (create, unlink, rename, link) use `open_parent`; calls that act
  on the resolved file (stat, access, readlink, chmod, chown, utimens, truncate,
  statfs, inotify, followed linkat) use `path_confined` + `open_confined_path`
  and operate on the O_PATH fd (`AT_EMPTY_PATH`) or its `proc_fd_path`.
  Unsandboxed paths keep their direct host call. A guest open confined with openat2 builds its request with `rooted_open_how`:
  openat2 answers EINVAL to modes and flags that openat ignores. Every confined lookup goes through `open_in_root`, which tries
  again on EAGAIN: the kernel gives that for a path with `..` while anything on the machine is renamed. `test_sandbox` and the
  host-side canary check in `run_tests.sh` cover each call.
- `open_parent` names a path ending in `.` or `..` as `.` inside that directory (`dotdot` marks the second): mapping would drop
  it, and rmdir would remove the directory itself. `open_host_fd` keeps a trailing slash, so `file/` is ENOTDIR.
- Read-only partitions (`BIFROST_ROOT_READONLY`, colon-separated guest directories; Asgard sets `/system`, `/system_ext`,
  `/product`, `/vendor`, `/apex`): in a sandbox nothing below them may change, as on Android's read-only mounts. Every
  mutating call checks the object it resolved, never the text of the path: `readonly_fd` on the resolved (O_PATH) fd or
  the guest's descriptor, `readonly_entry` on the confined parent plus name, and `open_host_fd`/`open_host_at` before a
  writing open. Errors follow Linux on a read-only mount: EROFS, EEXIST when a created name exists, EISDIR/EEXIST opens
  reaching the host as usual, EXDEV for a rename across the boundary or a hard link of a read-only file elsewhere (the
  link would make it changeable), W_OK access EROFS. A listed directory under `/data` (Asgard adds `/data/app` for an app's
  processes, whose files there are links to the installed package) is no mount but the system's folder: `readonly_fd` and
  `readonly_entry` return the error, EACCES there, and a change that only the owner may make uses `readonly_owner_error` (EPERM).
  `test_android_owners` covers those. A new mutating call (including an fd form) needs the same check;
  `test_sandbox` covers each one with a file that only the emulator protects, and its host post-check.
- The xattr family resolves like the other metadata calls: confined paths through `open_confined_path` (an l* call on
  a symlink names it under its confined parent), descriptors through the FdTable; a guest fd number never names a host fd.
- Library overlay (`open_overlay_path`, `overlay_target` in `HostPaths.cpp`): with no
  `BIFROST_ROOT`, a read-only open/stat/access/readlink of an absolute path under
  `/lib`, `/lib64`, `/usr/lib`, `/usr/lib64` or `/etc/ld.so.cache` is answered by the
  default rootfs only (`NO_OVERLAY` means "not overlaid"; any other failure is the
  answer, never a host fallback: a host x86-64 `/lib64/libGL.so.1` would otherwise stop
  the thunk stub). It reuses `open_rooted` (RESOLVE_IN_ROOT), normalizes `..` first with
  `lexical_normalize` (shared with `map_guest_path`), never applies to writes or while a
  sandbox is set, and a new read-only call site must try it before the host path. Run
  `Scripts/Testing/test_rootfs_discovery.sh` and the sandbox regressions.
- With no sandbox the guest cwd is the host cwd: `load_elf_file` starts `guest_cwd_` from
  `getcwd`, because guest paths are host paths and relative ones follow it. Only a program
  inside `BIFROST_ROOT` gets a guest-view cwd (`enter_root_cwd`). `test_guest_cwd.sh` covers it.
- Relative `AT_FDCWD` lookups follow the host cwd. A guest whose executable
  lies inside the root starts with the host cwd inside it
  (`enter_root_cwd`: the in-root launch directory, else the root), and
  `BIFROST_ROOT` is made absolute first. Host paths the emulator itself
  writes after loading must be absolute by then (`CoreDebugFlags` and `DebugFlags`, both parsed just before
  `enter_root_cwd` in `ElfLoading.cpp`; `Main.cpp`).
  Only an executable outside the root keeps the legacy host cwd.
- Task names belong to the Emulator: `/proc/self/comm` is the leader's,
  `/proc/self/task/<tid>/comm` (and `/proc/thread-self/comm`, rewritten in
  `open_guest_at`) reads and renames one guest TID with `comm_write`
  semantics. `/proc/self/task` lists the leader and the unfinished guest threads (`Emulator::task_ids`), each a
  directory holding `comm` and `stat` (`proc_stat_text(tid)`); `num_threads` in `/proc/self/stat` and every task's
  `stat`, and `Threads:` in `/proc/self/status`, count the same tasks. ART's `ZygoteHooks.preFork` waits on that count
  in `/proc/<pid>/task/<pid>/stat` (`WaitUntilSingleThreaded`) and aborts the fork after about 4 s. Guest TIDs are not
  host TIDs, and no task file may fall through to the host's. `test_prctl` and `test_managed_play_services_available`
  cover it.
- `/proc/meminfo` and the `sysinfo` syscall come from one view, `Core/GuestMemoryView` (the host's real free and
  available memory under a total capped at 8 GiB, `BIFROST_GUEST_MEMORY_MB`): never hard-code figures, because
  Android's `MemoryInfo`, Unity and Chromium size themselves from them. Keep toybox's first eight field names in order.
- `/proc/self/mem` and `/proc/self/pagemap` (also `/proc/<own pid>/…`) are served by `ProcMemoryNode` over the guest's
  address space, never the host's: mem reads and writes guest memory (EIO where unmapped); pagemap reports present, file-backed
  and exclusive-anonymous flags from the guest mappings with the frame number 0. Pagemap asks `Memory::page_kinds` for the
  pages a read covers (`set_pagemap_provider`), never the maps list: scanners read one entry at a time. Other pids' `/proc/<pid>/mem` stay denied.
- A served `/proc` file reports what Linux does, not its backing memfd: `Node::set_proc_identity` gives it the inode, mode and
  owner, `MemfdNode::fstat` one link, size 0 and no blocks, and statfs/fstatfs the procfs magic. `test_proc_rewind` covers it.
- `/proc/self/{maps,smaps,smaps_rollup,statm}` come from the guest's mappings (`Pseudo/ProcMemoryUsage.cpp`), with the use of each
  taken from the host's smaps of the guest window; a host mapping that spans several guest ones is shared out by size. `limits` is the
  guest's own table. The sums in `statm`, `stat` and `status` come from `set_map_totals_provider`, not from the list: Unity reads `statm` about
  60 times a second. What they call resident comes from `resident_pages`: the host's count without the file pages the emulator had when the guest
  started (`note_emulator_pages`, called by `Emulator::run` and `run_android` after the graphics libraries are loaded). Their share moves by tens of MB with the page cache. `numa_maps`, `map_files`, `syscall`, `stack` and `sched` are ENOENT: the host's show the emulator. Check a
  new `/proc/self` name for that before letting it fall through to the host. `test_proc_memory_usage` covers it.
- A task's `/proc/<pid>/status` is the complete status text with the debugger's name, state, ids, tracer and credentials filled
  in; `/proc/self/stat` takes state, times, nice and start time from the host process, `vsize` from the
  guest mappings and `rss` from `resident_pages`. An orphan (its starting parent died) sees parent 1. `Groups:` follows `Gid:` and keeps the kernel's trailing
  space: Crashpad, the crash reporter in Android's WebView, refuses the file otherwise. `test_proc_pid_status` covers it.
- `/proc/<pid>/task` of another process in the fork family comes from the debugger's shared table (`GuestDebugger::process_tasks`):
  its guest threads, each with `status` and `comm`. Look threads up by process and tid, because worker tids can repeat between
  processes. Any other pid stays denied in a sandbox. `test_proc_child_task` covers it.
- `/proc` lists the fork family's processes (`GuestDebugger::visible_processes`); an Android app sees only those with its own
  user id, as Android mounts `/proc` with `hidepid=2`. Another process's `stat`, `statm`, `cmdline`, `comm` and the target of `exe` are its
  own `/proc/self` answers: `GuestDebugger::process_file` puts a question in the shared table and that process's service thread answers
  through `own_process_file` (4 KiB at most, 200 ms, one question at a time; a stopped process doesn't answer: ESRCH). Never read the
  host's files for them. `stat` and `open` of another process's `exe` still give the caller's own program.
- Files and folders under `/proc/<pid>` belong to `process_uid`, the rest of `/proc` to root. A path relative to a served `/proc` folder
  resolves by the folder's name, because it has no host descriptor (`open_guest_path`, `stat_proc_path`). `test_proc_processes` covers all this.
- The maps provider returns a shared immutable list (`Yggdrasil::MapList`) that stays the same object until the guest's
  mappings, `brk` or the stack/vdso ranges change, and `/proc/self/maps` keeps the text built from the last list. Both
  caches are guarded by locks that `Emulator::fork_guest` does not hold, so they are only try-locked: a failed try means
  building without the cache, never waiting. `test_proc_maps_live` covers staleness and forking while threads read.
- `/proc` mappings and main-stack views describe real guest mappings without
  overlaps. `/proc/self/maps` follows `fs/proc/task_mmu.c` `show_map_vma`:
  real permissions, `s`/`p`, file offset, `major:minor` and inode of the file,
  a header ending in a space and names padded to column 73. File names use the
  guest view of the resolved path (`guest_view_of_host_path`, as fd readlink
  does). Report real process/thread identity and retain the existing fd-node
  ownership/lifetime rules.
- An Android app sees Android's owners, not the host user's (`AndroidOwners.cpp`, `kFolders`): stat, fstat and statx give it its own files, the
  system its folders, root `/system` and the like. In a `guarded` folder (`/data`, `/data/app`, `/data/user`, `/data/user/0` and the
  `user_de` ones) it has only the permissions of Android's mode: it can pass through, not list, create, remove, rename or chmod
  (EACCES, EPERM). Folders where Bifrost's own framework code writes from inside the app (`/data/misc`, `/data/system`) only show the
  owner. The host files keep the modes they have. A guest-controlled open goes through `open_for_guest`, a call that adds or removes a
  name through `android_create_error` or `android_remove_denied`; Bifrost's own opens call `open_host_at`. Judge the resolved
  descriptor, never the path's text. A process with a uid under 10000 (an unspecialized Zygote) isn't held to this, and what Asgard
  puts into those folders has to come from the host (`ensure_app_data` at each start; `SYSTEM_PACKAGES` in `android_managed.py` names the
  image's packages that need a folder: add a new one there). chown to the app itself becomes chown to the host user (`host_owner`).
  Another package's files look like the app's own. `test_android_owners` covers it.
- `/dev/random` and `/dev/urandom` use host entropy, not deterministic counters.
  Synthetic `/sys` CPU topology shares the emulator's configured guest CPU count
  with sysconf/getcpu/affinity interfaces; do not hardcode the developer's host.
  `/sys/class/power_supply` is the exception that mirrors the host (read-only, validated names, regular files, 4 KiB
  cap): Android's battery model reads it; `test_sysfs_cpu` covers it.
- Node ioctls marshal fixed-layout structs through guest Memory
  (`Nodes/TerminalIoctls.hpp`, `Nodes/InterfaceIoctls.hpp`); never hand a guest
  pointer to a host ioctl. Unknown requests stay `-ENOTTY`.
- Keep virtual nodes separate from host path translation. Preserve errno,
  symlink, directory iteration and host device behavior across that boundary.
- Run filesystem sandbox regressions and the affected proc/sys/device probes.

- Raw TCGETS/TCSETS use the 36-byte kernel termios layout, never host libc struct termios (which can be larger). Preserve guest buffer bounds on both real and synthetic TTY paths.
  TCGETS2/TCSETS2/TCSETSW2/TCSETSF2 (44-byte `termios2`) are answered the same way, synthetic terminal included: glibc 2.42+ implements `isatty`, `tcgetattr` and `tcsetattr` with them, so leaving them unhandled makes every terminal "not a tty" and breaks raw mode. `test_termios2` covers the ABI.
  A guest creates and drives its own pty through the host's `/dev/ptmx` and `/dev/pts/*` (plain `HostNode` passthrough; an Android guest sees its own ones only, `OwnTerminals`): the master's setup requests
  (TIOCGPTN, TIOCSPTLCK, TIOCGPTLCK, and TIOCGPTPEER, which returns a new descriptor and so lives in `HostNode::ioctl_thread`) and the tty controls
  (TIOCSWINSZ, TCFLSH, TCSBRK/TCSBRKP, TCXONC, TIOCOUTQ, TIOCPKT, TIOCEXCL/TIOCNXCL/TIOCGEXCL) are marshalled like TCGETS. TCFLSH, TCSBRK, TCXONC,
  TCSBRKP, TIOCSCTTY, TIOCNOTTY and the exclusive requests take a *value*: a zero argument is valid, never EFAULT. TIOCNOTTY is never forwarded
  (it would detach the emulator's own terminal); TIOCSCTTY is, and a plain run's EPERM (not a host session leader) counts as success because its
  session is virtual. A host-identity process answers TIOCGSID from the host so it agrees with `getsid`. `test_pty` (raw ABI, checked against a native
  x86-64 build on the real kernel) and `test_forkpty` (libc `openpty`/`forkpty` + exec) cover it.
  `dispatch_terminal_ioctl` answers a NULL argument with EFAULT only for the requests it handles that use the
  pointer; any other request falls through to the node (ENOTTY when nobody implements it). FIOCLEX/FIONCLEX
  change the guest descriptor's close-on-exec flag in the syscall layer, for every fd type, before a node sees
  them (CPython calls `ioctl(fd, FIOCLEX, NULL)` after each `fopen` and fails the open on EFAULT).
  `test_fcntl_owner` covers both, natively as well.
