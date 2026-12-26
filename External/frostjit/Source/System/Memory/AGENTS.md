# Guest memory

`Memory.cpp` owns the reservation, mapping index, access checks, file backing
and guest reads/writes; `Allocation.cpp` placement, mremap growth, unmapping
and free ranges; `Discard.cpp` madvise, mlock, userfaultfd and MREMAP_DONTUNMAP;
`HostUserfault.cpp` the host userfaultfd that backs guest registrations.
State shared between them goes in `MemoryInternal.hpp`.

- Guest memory is one host reservation: translate through the actual
  `window_base`/`window_size`, never a hardcoded address limit. Keep bounds,
  permission and crossing-page checks, including host-address overflow checks.
- Guest storage keeps the host's transparent-huge-page setting; the sparse
  per-page flag mirror calls `host_pages_no_huge()` (`Core/HostPagePolicy.hpp`)
  after mapping.
- The window is the largest power of two the host grants, 512 GiB to 64 TiB,
  capped by the constructor's `window_max`. Binder realm processes and the
  broker's per-endpoint mirrors use `BINDER_REALM_WINDOW_SIZE` (512 GiB, a
  Android 15 GKI's 39-bit address space): one broker process holds up to 128 mirrors,
  and full-size windows exhaust the host's 47-bit user space after eight.
- The readable header page before the window, `WINDOW_GUARD_GAP` (1 GiB) of
  `PROT_NONE` below its base, holds the JIT's software-check flag, the
  top-byte mask (`JIT_UNTAG_MASK_OFF`, `DATA_ADDRESS_MASK`) and
  two per-width tables of bounds (`window_size - width + 1`): the gate
  (`JIT_WINDOW_LIMITS_OFF`, 0 while software checks are on) and the real bounds
  (`JIT_WINDOW_BOUNDS_OFF`), plus the address of `direct_page_flags_`
  (`JIT_PAGE_FLAGS_OFF`). Generated code reads them through the window
  register; change the flag and gate only through `set_software_checks`, and keep
  offsets and contents in step with `window_size_`. Keep the gap empty and the
  header outside it: unguarded JIT code adds a guest address to the base with no
  bound check, so an address just below 2^64 wraps into the gap and must fault
  (`jit_window_bounds`); offsets must fit a 32-bit displacement.
- `map_file` calls the exec-map hook (`set_exec_map_hook`) after it releases `mu_`, once per file mapped with
  `PROT_EXEC`; the hook may take Memory locks and read guest memory, and must not retain `fd`.
- `set_file_close_hook` replaces `::close` for the descriptor kept for a mapped file; it runs under `mu_`. Closing one drops the
  process's record locks on that file, which only the host program can judge.
- `lock_pages` and `advise_fork` act on the window's host pages, which outlive a guest mapping: every path that
  unmaps or reuses pages must call `reset_host_page_state`, or a later mapping there is wiped in forked children.
- `write()` stores each 2/4/8-byte element (and 16-byte halves) with a single
  host access. Never route instruction-sized guest stores through a
  runtime-sized `memcpy`: its overlapping moves replay the store and can undo
  another CPU's write (see the JIT guide's guest memory barriers).
- File-backed MAP_SHARED and MAP_PRIVATE mappings retain their host backing
  and file identity. Never preload them into anonymous copies. Detach partial
  replaced/unmapped aliases before zeroing anonymous storage. Preserve identity
  through fork/remap and refault file contents after MADV_DONTNEED. `mu_` is held across a host fork
  (`mutex_for_fork`) and re-initialized in the child (`reset_mutex_in_fork_child`): a read/write lock copies its
  queue of waiting writers, which the child cannot serve.
- File-backed `mremap_grow` walks the file and VMA indexes in order, checks each page's identity and offset, and
  restores adjacent pages of equal permissions together. Do not extend private copying past the file's last page.
- `mremap_grow` takes a whole allocation or a part of one or several (`is_whole`, `is_tracked`). Shrinking a part only needs its
  first page mapped; an anonymous range with file pages in it is refused. A moved private file mapping is a copy, so later
  changes to the file don't show in it, unlike on Linux.
- `mprotect_guest` changes what is mapped before a hole and then fails with ENOMEM; `sync_shared` writes everything back first.
  Both are Linux's order, so a caller that failed must still invalidate translations.
- `mappings_snapshot` builds `/proc/self/maps` from `vmas_`, splitting runs at
  protection, file identity and offset discontinuities. Loader-copied ELF
  pages are named with `name_image`; `detach_file_locked` drops those names
  wherever storage is replaced or unmapped (mprotect keeps them).
- The snapshot is a shared, immutable list rebuilt only after `mappings_generation_` moves. Every function that changes
  `vmas_`, `file_pages_` or `image_runs_` calls `mappings_changed_locked()` under the exclusive `mu_` (today
  `split_vma_locked`, `erase_vma_locked`, `set_mapping_locked`, `forget_images_locked`, `detach_file_locked` and
  `map_file`); a new place that changes them must too, or maps goes stale (`test_proc_maps_live`). Not every exclusive
  `mu_` section does: `compare_exchange` and `read_access` take it on hot paths. Backings of one device and inode share
  one identity within a build, so the path is read once.
- `mapping_totals` answers a host that only needs sums (Bifrost's statm, stat and status) from `vma_totals_`. Whatever adds, removes or
  reprotects an entry of `vmas_` calls `count_vma_locked` (splitting and merging change no sum), and whatever changes `file_pages_` adds
  `shared_data_locked` of the range before and takes it off after, since `data` leaves out shared pages. Games ask many times a second: a
  snapshot took about 3 ms and a walk over `vmas_` 0.26 ms. Keep its answers equal to the snapshot's.
- `page_kinds` classifies a run of pages (unmapped, anonymous, file-backed or loader-named) under one lock for
  `/proc/self/pagemap`; keep it in step with what `mappings_snapshot` calls file-backed, and never build a snapshot per entry.
- `executable_aliases` follows shared views by device, inode and file offset. `shared_views_` borrows each
  backing from `file_pages_`. Call `drop_file_page_locked` before erasing or replacing a page and clear the
  negative page hint through `mappings_changed_locked` when mappings or permissions change. Return guest ranges
  before acquiring any JIT lock. `test_shared_alias` warms a miss, enables execution and rewrites the code.
- `protect_range` must check the host operation before publishing permissions, even for a writable fd.
  A write seal can forbid the upgrade. Preserve the original errno when restoring a partially changed range.
- `shared_futex_word` returns the host address for a word whose MAP_SHARED
  file mapping has the read bit. It strips a data tag first, as the kernel keys a shared futex by its page.
  The page flag `PAGE_PRIVATE_FUTEX` (0x40) caches only the absence of shared file backing, never a host pointer.
  A new shared alias must clear it under exclusive `mu_` before the host mapping changes, as `map_file` does.
  Anonymous MAP_SHARED memory is covered when the host maps it as a file: Bifrost's `mmap` backs it with a memfd, up to
  4 GiB, since `file_pages_` has an entry per page. A larger one is private memory, so a fork child does not share it.
- `set_late_tag_strip` only orders the JIT's tag strip and bound compare (`FrostJIT::lazy_tags`); it never changes a result.
- A file can get shorter while mapped, and the host then raises SIGBUS for the lost pages. `PAGE_FILE` (0x08) marks every
  page in `file_pages_`: `map_file` sets it, `detach_file_locked` clears it and `set_mapping_locked` keeps it. `check_access`
  returns whether it saw one, and a C++ access to guest memory must then call `check_file_pages` (one instruction, up to 64
  bytes) or `copy_file_pages` (longer) first; the JIT's direct reads of code go through `read_mapped_code`. All recover through `host_access_recovery`, called by the JIT's SIGBUS handler
  and, without the JIT, by the host's own (`file_page_fault_handler` in Bifrost; an embedder without one has no protection). Probing every page instead cost the interpreter 45%. A file cut by another
  process between `check_file_pages` and the access still raises SIGBUS; mremap's private copies are not covered either.
- `data_address` strips a tag only under data TBI (accesses); `untagged_address`
  always does, for the memory-management syscalls (see the syscall guide).
- MADV_REMOVE punches writable shared file mappings; reject unsupported,
  private, read-only and unmapped ranges with the appropriate errno. Do not
  report successful discard while retaining stale data. Check wrapping lengths.
- userfaultfd SIGBUS mode supports ART's CMC GC. Preserve MISSING/REGISTERED
  bits, missing-page JIT guards, registration lifetime and precise retry state.
  DONTUNMAP moves each run of equal permissions with the host's own
  `mremap(MREMAP_DONTUNMAP)`, so it never reads or copies the pages of ART's
  512 MiB-1 GiB pools under the exclusive `mu_`; the old range's flags turn
  MISSING before the move. A run across host VMAs that the host refuses (`EFAULT`)
  is halved until each part moves (`move_run_locked`); any other refusal (Linux before 5.7) copies it page by page;
  `set_host_page_moves(false)` forces that path for tests. Keep its RSS
  regression, native-kernel comparison and `memory_dontunmap` (both paths leave
  the same flags; the move costs under half the copy). Change page flags
  only through `set_page_flags_locked` (it keeps the software-check count and
  flag), and keep `software_check_page` limited to pages whose host protection
  admits a wrong native access. MISSING is exact only on registered pages:
  registration refreshes it from pagemap plus page contents (host THP populates
  untouched pages). Page access follows arm64's `protection_map` without Enhanced
  PAN (`effective_page_prot`): write or execute implies read. Change host
  protection once per run of equal permissions, not per page; page flags and
  userfaultfd bits stay per page.
- A `PROT_NONE` mapping writes no page flags, so reserving 1 TiB is as quick as one page: pass the final permissions to
  `mmap_alloc` and its siblings for anonymous memory, never read/write first. The exception is a new mapping over inaccessible pages
  while userfaultfd tracking is on: `set_mapping_locked` visits them to drop the old range's MISSING/REGISTERED bits, which a new mapping
  does not inherit (`test_userfaultfd` compares with the kernel; `test_mem_reservation` times the reservation).
- Every range the guest registers is also armed on the host (`HostUserfault.cpp`, SIGBUS feature, user mode), whatever it holds.
  Unguarded JIT code (`FrostJIT::access_unguarded`) notices a missing page only through that fault, and checked code needs
  it when a page goes between its check and its access. `uffd_register` arms the range first and reads pagemap after, so
  only a fill can populate a page in between; `host_arming_` makes a fault in that window wait for the flags. A page that
  is missing but still has a zero host page is discarded, or it would not fault. `host_covers_missing()` says all of this
  holds (userfaultfd, `MREMAP_DONTUNMAP`, a readable pagemap, no refused call or copied move). It only ever goes off, and a
  syscall that can turn it off (userfaultfd ioctls, DONTUNMAP, MADV_DONTNEED) then calls `Emulator::require_jit_guards`.
- Armed pages are installed only by host `UFFDIO_COPY`/`ZEROPAGE`; every path that maps over, copies out
  of or unregisters a range calls `disarm_host_userfault_locked` first, or the emulator faults on its own registration
  under `mu_`. Only the JIT's SIGBUS handler enables arming (`enable_host_userfault`); it replays a fault outside
  generated code once the page is filled (`resolve_host_userfault`), zeroing it after 1 s. `--no-jit`, a refused
  `userfaultfd` (seccomp, old kernels) and a second `Memory` keep the software flags alone, where an access can still
  slip between a check and a move and lose a write (seen a few times in ten thousand moves).
- A move hides a registered destination (flags 0) before the old flags change and publishes it after the pages arrive;
  `check_access` re-reads the flags under `mu_` for that. It takes `mu_` before it reports a missing page too, as the
  kernel's fault takes the mapping lock: the flags change before the host move, and until that ends another CPU can still
  write the page through its old address. A handler let in early copied the page without that write
  (`userfaultfd_threads`). So never call `check_access` with `mu_` held. `uffd_fill` reads its source under the same exclusive lock
  that installs it. Without either, a handler on another CPU installs what the destination held before the move (seen
  as ART calling a zero entry point).
- While tracking is on, MADV_DONTNEED marks every discarded private page MISSING, registered or not. Registration
  makes the bit exact (`refresh_missing_locked`): set without a host page-table entry, clear with contents, and kept on a
  zero page that was discarded (a huge page fills untouched neighbours). The loop runs under the exclusive `mu_` over ART's pools,
  so it skips file pages with one ordered walk of `file_pages_` (an entry per mapped file page: a lookup per page made
  a 512 MiB discard take 10 ms with 1 GiB of files mapped) and leaves pages already missing alone. `test_userfaultfd`
  covers a file page between discarded anonymous ones.
- Android leaves guest page zero unmapped for implicit null checks. Linux
  profiles retain their separate zero-page behavior.
- Allocation reuses freed holes while respecting live mappings and tracked
  aliases. `brk` rounds to page boundaries and must not collide with mmap storage.
- Unhinted mappings above `LOW_REGION_SIZE` come from `high_next_`, which only moves
  up, and every hinted or fixed mapping above it pushes it past itself; the space it
  skips is in neither `free_ranges_` nor reach of the bump. When it cannot fit a
  request, `mmap_alloc` takes the first hole `find_gap_locked` finds in `vmas_` and
  zeroes it as a reused range. A 512 GiB realm window must still place Chromium's
  16 GiB PartitionAlloc reservation (its absence aborted Zenless Zone Zero's WebView).
  Keep that fallback, and never hand out a range that overlaps a live mapping.
- `allocations_` is an ordered map of disjoint ranges; munmap and MAP_FIXED find
  overlaps with `allocation_overlaps_locked` (one predecessor plus a forward
  walk), not a full scan. Every insertion must keep ranges disjoint: evict
  (fixed), refuse (no-replace) or take free/bump space.
- Host writebacks ask `allocation_room` how many bytes at one guest address are
  safe (one map lookup). `allocations_snapshot()` copies the whole map: never
  call it per thunk call. Graphics thunks bounce arguments on hot paths, and
  the map grows with every guest mmap.
- Relevant regressions: `test_shared_alias`, `test_madv_remove`,
  `test_userfaultfd`, `userfaultfd_threads` (writers during moves; JIT run only, skipped where the host refuses userfaultfd),
  `test_mem_guard`, `test_lse_inline` (store replay),
  `memory_high_gap` (a 16 GiB reservation in a 512 GiB window whose cursor a hinted
  mapping pushed to the top; host `Memory` test, JIT run only), `memory_dontunmap`
  (DONTUNMAP of a 1 GiB pool by host move and by copy, reads of the destination during a move, and accesses past
  their check; host test, JIT run only);
  `memory_allocation_room` (the room query against a full scan; host test, JIT run only);
  rebuild fixtures before comparing modes.
  Known concurrent C++ copy versus mprotect/unmap limitations are documented in
  [the JIT guide](../../../Docs/JIT.md); do not claim native JIT recovery covers them.
