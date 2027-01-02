# ELF loading and dynamic linking

- Even static guests need a DynamicLinker for runtime thunk dlopen. Reject
  non-AArch64 on-disk ELFs; host GL/SDL libraries select thunk registration,
  rather than being mapped as guest machine code. Absolute-path failures retain
  the existing soname/root/toolchain search behavior.
- Precedence of thunk over a real AArch64 file (`thunk_overrides_found_lib_`): a
  libGL/libEGL/libGLESv2/libwayland-/libgbm/libvulkan copy found in the rootfs or
  system directories yields to the host thunk (a mapped Mesa has no display to
  talk to). A copy reached through the parent's RUNPATH/RPATH or `LD_LIBRARY_PATH`, and
  anything under `/system`, `/vendor`, `/apex`, keeps loading. `--guest-ld` is separate:
  there a real rootfs file wins (below).
- Every ELF file the loader reads is untrusted: a non-empty PT_LOAD file range or program-header range
  is checked against the file size, and
  address arithmetic against overflow, before any byte is copied. `ElfLoader::load` does this for programs and
  `--guest-ld` interpreters; the native-linker interpreter copy in `Emulator::load_elf_file` repeats the same checks and
  throws `interpreter: ...`. A pure BSS segment has no bytes to copy; GNU ld can put its nominal aligned offset past
  EOF. Keep the two in step. `test_elf_bss_only.sh` covers GNU ld output in both paths;
  `test_interp_elf_validation.sh` checks that the legacy path still rejects invalid file-backed segments.
- `/proc/self/maps` must contain non-overlapping real ELF/interpreter extents.
  Loading the interpreter does not extend the main ELF's end address; Bionic
  and glibc use the mapping containing SP to find the main stack. Every loader
  that copies PT_LOAD bytes names their file pages (`Memory::name_image`) with
  the file it read, so maps attributes them like kernel file mappings.
- glibc variant-I TLS reserves `TLS_PRE_TCB_SIZE` immediately below TP, with
  module TLS below the pthread descriptor. Keep `allocate_static_tls`,
  `allocate_thread_tls`, the syscall `_dl_allocate_tls` handler and patched
  `dl_tls_static_size` consistent. Do not add the descriptor size twice or
  apply this layout to musl's separate convention.
- A new thread's TLS comes from the mapped PT_TLS image (`tls_image_addr()`), like glibc's `l_tls_initimage`.
  `tls_template_addr` for startup and static-slot modules is the main thread's live block: never copy threads from it.
  `test_dyn_tls_template` covers this.
- Native dynlink must establish the existing main-thread pthread descriptor
  fields, not only module TLS. glibc hook offsets are detected from the actual
  loader implementation rather than pinned to one distro's struct layout.
- `index_symbols` records the winning `memcpy`/`memmove`/`memset` (ifunc already resolved) in the emulator's
  `NativeLibcRoutines` for the host-native path; the table outlives the linker (`set_native_libc`, set where the linker is
  created). A libc the guest's own linker loads (Android's Bionic) never reaches it; `Memory`'s exec-map hook records those
  from the mapped file's symbol table instead, and the `inflate` of Android's `libz.so` (a stripped libc, such as glibc's under `--guest-ld`, records nothing).
- Keep parsing, relocations, symbol/version lookup, ifunc resolution and dlopen
  lifetimes coherent across the `DynamicLinker/` split. Its private header owns
  shared ELF layouts/constants; trace configuration belongs in shared helpers.
- A library's segments get their program headers' permissions only after its last relocation (`protect_segments_`): text
  relocations write to read-only segments, and ifunc resolvers run in between. Code the loader or a thunk writes itself
  (the ld-linux shim, missing-symbol stubs, trampoline pages) is made read+execute once it is complete; `mmap_alloc`'s
  default is read+write, so new emitted code needs `mprotect_guest`. `test_text_relocations.sh` covers both.
- A strong function import that nothing defines gets `missing_function_stub_` (`DynamicLinker/MissingSymbols.cpp`),
  not 0: calling it writes ld.so's `symbol lookup error` line to the guest's stderr and exits 127. Every place that
  binds a slot calls it (three in `Link.cpp`, two in `Dlopen.cpp`), and a new binding path must too. Weak and data
  references stay 0 (programs test them), a word that is not a PLT slot is stubbed only when its symbol is typed as a
  function, and it reports at the call, never at load, so a program with an unused missing import still runs. Under
  `--guest-ld` the guest's ld.so does its own reporting. `test_missing_symbol.sh` covers it.
- ld.so never runs the main executable's initializers; `__libc_start_main` does.
  glibc 2.34+ runs the program's non-NULL `init` (legacy `_start`, imports
  `__libc_start_main@GLIBC_2.<34`) or else walks `link_map`, which native dynlink
  does not populate. `run_init_arrays_` therefore runs the main object's
  `DT_INIT`/`DT_INIT_ARRAY` only for modern-start executables
  (`legacy_start_runs_init_`); running them for legacy ones doubles every
  constructor. Do not size symbol scans by `symtab_count` (misses imports).
- `--guest-ld` (`Emulator::set_guest_linker`) execs a PT_INTERP program like the
  kernel: the program loads unrelocated (`defer_relocations_to_interp`), the
  interpreter loads from the rootfs through `ElfLoader::load(reserve_image)`,
  `entry_` is the interpreter and `AT_ENTRY`/`AT_BASE` carry the rest; no
  `DynamicLinker` is created for it. A guest glibc `ld.so` reads only
  `/etc/ld.so.cache`, which `Scripts/Setup/make-ld-cache.py` writes (and
  `ldconfig -p -C` can verify). Thunked libraries (libGL, libSDL2, libvulkan,
  audio, ...) have no rootfs file: when a `--guest-ld` open of one fails with
  ENOENT, `open_guest_at` returns `Emulator::open_thunk_stub`, a memfd holding
  `build_thunk_stub_elf`'s ET_DYN whose functions branch (x16) to the existing
  thunk trampolines. Keep it relocation-free with a writable PT_DYNAMIC (ld.so
  adjusts it in place); the thunks must be initialized first, and a row must name the library that really has the function
  (`pa_simple_*` under `libpulse-simple.so.0`), or programs that link it don't start. A real AArch64
  file of that name in any directory ld.so searches (LD_LIBRARY_PATH,
  `ld.so.conf`, the defaults) wins, as with the native linker: ld.so tries the
  directories in turn, so answering the first miss would shadow a real
  library (dhewm3's `libopenal.so.1` lost `alcIsExtensionPresent` that way).
  `--guest-ld` forwards the host `LD_LIBRARY_PATH` to the guest, in guest
  paths; the default environment omits it for the native linker. Run
  `run_tests.sh --guest-ld` alongside the default dynamic suite. With a
  discovered rootfs and no `BIFROST_ROOT`, the guest linker's own opens (interpreter
  via `open_host_fd`, libraries, `ld.so.cache`) resolve through the VFS library
  overlay (see the VFS guide); the thunk-stub check (`is_guest_library`) uses
  the same opens so it sees what ld.so sees.
- Under `--guest-ld` the emulator does not index the guest's libc. Threads it creates itself
  (`spawn_sdl_thread`, audio pump, SDL filter worker) call `Emulator::mark_guest_multithreaded_`, which clears
  `__libc_single_threaded` (found by `GuestLibcSymbol` in the mapped libc); skipping it lets malloc run unlocked.
  Their TLS comes from `Emulator::allocate_thread_tls_`: the guest `ld.so`'s `_dl_allocate_tls` under `--guest-ld`
  (glibc), else `allocate_thread_tls` (built-in linker; musl keeps this layout). Under either linker it then runs libc's
  `__ctype_init`, as glibc's `start_thread` does, or `isalpha` and `%.3f` go wrong on glibc before 2.42 (null ctype
  pointers) and the thread ignores `setlocale` after it. `test_dyn_sdl_thread_malloc` covers it, also with `--guest-ld`.
- `RootfsSetup` implements `--setup-rootfs`: it only locates and runs `install-rootfs.sh` (a checkout's, or an installed
  package's `share/bifrost/setup` copied to `$XDG_CACHE_HOME/bifrost/setup` first; status 127 without either); the build
  stays in the scripts. `debian/rules` installs that tree, so a script the installer needs must be added there.
- `--binfmt on|off|status` runs `Scripts/Setup/binfmt.sh` the same way, in place. It writes the kernel's entry and `/etc/binfmt.d/bifrost.conf` as
  root, never touches another program's entry, and sets no flags: with `C` a setuid program would run the emulator as root.
  `Scripts/Testing/test_binfmt.sh` uses a user namespace's own list.
- `LibrarySearch` walks DT_NEEDED as ld.so would. `Main` calls `report_missing_libraries` when a `--guest-ld` program ended with 127, so a
  normal launch pays nothing; `--setup-rootfs --for PROGRAM` turns the same list into the installer's `--library` options. Which names the
  host backs comes from the thunk tables (`Emulator::host_backs_library`), never from a second list. `fetch-game-libs.py --library` finds
  the package in Debian's Contents index and leaves out only `HOST_BACKED`; `--games` also skips the rest of `EXCLUDED`. The two
  keep separate records, because `--games --check` compares its own. `test_setup_rootfs.sh` and `test_rootfs_library_fetch.py` cover both halves.
- Rootfs profiles: `rootfs.d/NAME` beside the default rootfs, chosen by `BIFROST_ROOTFS_PROFILE` (set by
  `--rootfs-profile` / `[paths] profile`); a profile is library-only like a discovered rootfs, an uninstalled one is an
  error in `Main`, and `BIFROST_ROOT` outranks it. `fetch-game-libs.py` must keep the host-backed libraries (audio,
  GL, windowing) out of a rootfs.
- `RootfsDiscovery` picks the library root: `BIFROST_ROOT` (the sandbox, set by
  `--rootfs`, the environment or `[paths] rootfs`), else the first default rootfs
  (next to the executable, `$XDG_DATA_HOME`/`~/.local/share`, `/usr/{local/,}share`).
  A discovered root only adds library directories in `find_library`; it must never
  set `BIFROST_ROOT` or confine guest paths. Any native link failure, a missing libc
  included, is fatal (`load_elf_file` throws): there is no guest `ld.so` fallback,
  and an unrelocated program only crashes. `--guest-ld` is chosen up front. `Scripts/Setup/install-rootfs.sh` produces the installable
  tree ([ROOTFS.md](../../../Docs/Development/ROOTFS.md)); keep its destinations and the
  default candidates in step. `test_rootfs_discovery.sh` copies the binary away from the
  checkout so the bundled toolchain cannot mask a lookup failure.
- Android runtime (`--android-runtime` bootstrap and `execve`): PT_INTERP must be a Bionic `linker64`, else the error
  names the program and interpreter. An image without PT_INTERP (static Bionic executable, or `linker64` as the program)
  runs itself with `AT_BASE` 0 and no second image; `linker64` then loads `argv[1]`. `test_android_bionic.sh` covers both.
- Run glibc/musl dynamic tests, dlopen/thread/TLS regressions and static startup
  with the correct toolchain and rootfs. Static stand-ins do not test dynlink.
