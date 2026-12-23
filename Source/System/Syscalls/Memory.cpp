// Memory.cpp — memory-management syscalls: mmap/munmap/mremap/
// mprotect/madvise/msync/brk.
//
// All case bodies are extracted verbatim from the original Syscalls.cpp
// ; they reference the same private Emulator members
// (mem_, brk_, brk_start_, brk_mu_) via the friend declaration in
// core/emulator.h.
#include "System/Core/Emulator.hpp"
#include "System/Memory/Memory.hpp"
#include "System/Core/CPU.hpp"
#include "System/Core/Signals.hpp"
#include "System/Core/Signals.hpp"
#include "System/Core/DebugFlags.hpp"
#include "System/Syscalls/Syscalls.hpp"
#include "System/Syscalls/Files/FilesInternal.hpp"
#include <errno.h>
#include <fcntl.h>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <sys/resource.h>
#include <mutex>
namespace arm64emu {
// Resolve a guest file descriptor to its host file descriptor, or -1 if
// the guest fd is invalid or does not wrap a host fd. mmap() with a
// file-backed mapping needs the real host fd for its host file alias (FdTable allocates guest fds independently
// of the host fd numbers, so the two are NOT interchangeable).
static int resolve_host_fd(Emulator& emu, int guest_fd) {
    auto node = emu.fds().get(guest_fd);
    if (!node) return -1;
    return node->host_fd();
}
// The guest's own RLIMIT_MEMLOCK, which it may have set below the host's: EPERM if it is 0, ENOMEM if `size` is above it.
static int lock_limit_error(Emulator& emu, uint64_t size) {
    Emulator::Rlimit64 limit;
    if (!emu.get_rlimit(RLIMIT_MEMLOCK, limit)) return 0;
    return limit.cur == 0 ? EPERM : size > limit.cur ? ENOMEM : 0;
}
int64_t syscall_mem(Emulator& emu, CPU& cpu, uint64_t num) {
    uint64_t a0 = cpu.regs[0], a1 = cpu.regs[1], a2 = cpu.regs[2];
    uint64_t a3 = cpu.regs[3], a4 = cpu.regs[4], a5 = cpu.regs[5];
    (void)a3; (void)a4; (void)a5;
    auto& mem_ = emu.mem_;
    auto& brk_ = emu.brk_;
    auto& brk_start_ = emu.brk_start_;
    auto& brk_mu_ = emu.brk_mu_;
    auto& graphics_ = emu.graphics_;
    // arm64 Linux strips the tag from the address of munmap, mremap (the old one), mprotect, msync and
    // madvise (untagged_addr in mm/), whether or not the caller enabled the tagged-address ABI. mmap's
    // hint, brk and mremap's new address stay as passed.
    if (num == 215 || num == 216 || num == 226 || num == 227 || num == 233 || num == 288) a0 = Memory::untagged_address(a0);
    switch (num) {
        case 222: { // mmap
            // a0=addr, a1=length, a2=prot, a3=flags, a4=fd, a5=offset
            uint64_t addr = a0;
            uint64_t length = a1;
            uint64_t prot = a2;
            uint64_t flags = a3;
            constexpr uint64_t BIFROST_MAP_ANONYMOUS = 0x20;
            if (length == 0) { cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-22)); return 0; } // EINVAL
            // Exactly one kind of mapping. MAP_SHARED_VALIDATE is for files and refuses flags that MAP_SHARED ignores.
            constexpr uint64_t PLAIN_FLAGS = 0x7c07f933;  // LEGACY_MAP_MASK, include/linux/mman.h, on arm64
            const uint64_t kind = flags & 0xf;
            if (kind != MAP_SHARED && kind != MAP_PRIVATE && (kind != 3 || (flags & BIFROST_MAP_ANONYMOUS))) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            if (kind == 3 && (flags & 0xffffffffu & ~PLAIN_FLAGS)) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EOPNOTSUPP)));
                return 0;
            }
            // Sanity-check the length: real Linux rejects absurdly large
            // mmaps based on RLIMIT_AS and available address space. A 64 GiB
            // cap applies to mappings that can commit memory (the strict
            // per-allocation cap, Memory::MAX_MMAP_LENGTH = 4 GiB, is
            // enforced inside mmap_alloc below). Virtual reservations
            // (MAP_NORESERVE or PROT_NONE) cost nothing until committed, so
            // only the guest address space limits them, as on Linux: V8 and
            // other runtimes reserve TiB-scale regions.
            constexpr uint64_t MAX_MMAP_SANITY = 64ULL * 1024 * 1024 * 1024;
            const bool virtual_only = (flags & 0x4000) || prot == 0;
            if (length > MAX_MMAP_SANITY && !virtual_only) {
                cpu.regs[0] = static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM));
                return 0;
            }
            // Linux requires file offsets to be page aligned and a valid
            // descriptor for every non-anonymous mapping. Validate before
            // reserving guest address space so failures leave no mapping.
            if ((flags & BIFROST_MAP_ANONYMOUS) == 0) {
                if ((a5 & Memory::PAGE_MASK) != 0) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                    return 0;
                }
                int64_t guest_fd = static_cast<int64_t>(a4);
                auto device = emu.fds().get(static_cast<int>(guest_fd));
                if (device) {
                    int64_t result = device->mmap_guest(mem_, addr, length, prot, flags, a5);
                    if (result != yggdrasil::Node::IOCTL_NOT_HANDLED) {
                        cpu.regs[0] = static_cast<uint64_t>(result);
                        return 0;
                    }
                }
                int host_fd = guest_fd >= 0
                    ? resolve_host_fd(emu, static_cast<int>(guest_fd)) : -1;
                if (host_fd < 0) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EBADF)));
                    return 0;
                }
                // Check access before MAP_FIXED can evict the old mapping.
                const int mode = ::fcntl(host_fd, F_GETFL) & O_ACCMODE;
                if (mode == O_WRONLY || ((flags & 1) && (prot & PROT_WRITE) && mode == O_RDONLY)) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EACCES)));
                    return 0;
                }
                struct stat st;
                if (::fstat(host_fd, &st) < 0) {
                    ret_errno();
                    return 0;
                }
            }
            // Shared anonymous memory is an unnamed file, as in the kernel (shmem_zero_setup): a forked child maps the same pages.
            // File pages are tracked one by one, so a reservation too large for that stays private.
            constexpr uint64_t MAX_SHARED_ANONYMOUS = 4ULL * 1024 * 1024 * 1024;
            ScopedHostFd shared_memory(-1);
            if ((flags & BIFROST_MAP_ANONYMOUS) && (flags & 3 & MAP_SHARED) && length <= MAX_SHARED_ANONYMOUS) {
                shared_memory.fd = ::memfd_create("bifrost-shared", MFD_CLOEXEC);
                if (shared_memory.fd < 0 || ::ftruncate(shared_memory.fd, static_cast<off_t>(
                        (length + Memory::PAGE_MASK) & ~uint64_t(Memory::PAGE_MASK))) < 0) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM)));
                    return 0;
                }
            }
            const bool file_backed = !(flags & BIFROST_MAP_ANONYMOUS) || shared_memory.fd >= 0;
            const uint64_t file_offset = shared_memory.fd >= 0 ? 0 : a5;
            constexpr uint64_t BIFROST_MAP_FIXED          = 0x10;
            constexpr uint64_t BIFROST_MAP_FIXED_NOREPLACE = 0x100000;
            if (prot & ~uint64_t(7)) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            // MAP_NORESERVE and PROT_NONE are virtual reservations. They
            // still have a mapped VMA and permissions are applied below.
            const bool virt_reserve = (flags & 0x4000) || prot == 0;
            // File contents go in through a writable mapping, and the requested permissions are applied after that. Anonymous
            // memory has them from the start: a PROT_NONE reservation, which can span TiB, then never visits its pages.
            const uint8_t initial_prot = file_backed ? Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE
                                                     : static_cast<uint8_t>(prot);
            // Linux requires a page-aligned addr for MAP_FIXED /
            // MAP_FIXED_NOREPLACE (otherwise -EINVAL). Check here so the
            // allocator never sees an unaligned fixed base.
            if ((flags & (BIFROST_MAP_FIXED | BIFROST_MAP_FIXED_NOREPLACE)) &&
                (addr & Memory::PAGE_MASK) != 0) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            // A wrapping length produces a tiny addr+length and bypasses
            // every overlap check below. Reject it (Linux -EINVAL).
            if ((flags & BIFROST_MAP_FIXED_NOREPLACE) && addr + length < addr) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            // ── MAP_FIXED_NOREPLACE ─────────────────────────────────────
            // MAP_FIXED_NOREPLACE returns the exact requested address, or -EEXIST if it overlaps an existing allocation, as Linux
            // does. Game engines and allocators use it to reserve address ranges without overwriting mappings.
            if (flags & BIFROST_MAP_FIXED_NOREPLACE) {
                std::lock_guard<std::mutex> brk_lock(brk_mu_);
                if (addr < brk_ && brk_start_ < addr + length) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EEXIST)));
                    return 0;
                }
                // Check and reserve in one Memory lock. The range metadata
                // includes ELF PT_LOAD, brk, stack, and PROT_NONE mappings.
                uint64_t mapped = mem_.mmap_fixed_noreplace(addr, length, virt_reserve, initial_prot);
                if (mapped == UINT64_MAX) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EEXIST)));
                    return 0;
                }
                if (mapped == 0) {
                    ret_host(static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM)));
                    return 0;
                }
                if (file_backed) {
                    const int error = mem_.map_file(addr, length, shared_memory.fd >= 0 ? shared_memory.fd
                        : resolve_host_fd(emu, static_cast<int>(a4)), file_offset, prot, flags & 1);
                    if (error) {
                        mem_.untrack_allocation(addr, length);
                        ret_host(static_cast<uint64_t>(-static_cast<int64_t>(error)));
                        return 0;
                    }
                    if (shared_memory.fd < 0 && graphics_.ready() && graphics_.owns_fd(static_cast<int>(a4)))
                        graphics_.set_guest_fb_addr(addr);
                }
                int protection_error = ENOMEM;
                if (!mem_.mprotect_guest(addr, length, static_cast<uint8_t>(prot), &protection_error)) {
                    mem_.untrack_allocation(addr, length);
                    ret_host(static_cast<uint64_t>(-static_cast<int64_t>(protection_error)));
                    return 0;
                }
                // The range may be one a racing munmap has released but not yet invalidated.
                emu.invalidate_jit_range(addr, length, CodeInvalidation::Map);
                ret_host(addr);
                return 0;
            }
            // ── MAP_FIXED overlap with brk region ──────────────────────
            // musl's mallocng uses MAP_FIXED to carve pages out of the brk
            // region for its meta_area slots. The pattern is:
            //
            //   brk(0)                  → returns B (initial brk)
            //   brk(B + 2*pagesize)     → extends brk to [B, B+2*pagesize)
            //   mmap(B, pagesize, PROT_NONE, MAP_FIXED|MAP_ANON, ...)
            //       → marks [B, B+pagesize) as a guard page
            //   mprotect(B+pagesize, pagesize, PROT_READ|PROT_WRITE)
            //       → makes [B+pagesize, B+2*pagesize) the meta area
            //
            // If we let the MAP_FIXED mmap "own" those pages but leave
            // brk_ pointing past them, a later brk(new) call could
            // re-map the same pages via map_range and corrupt musl's
            // metadata. To prevent that, when a MAP_FIXED mmap lands
            // inside [brk_start_, brk_), we push brk_ forward past the
            // mmap'd region. This is the same behavior the Linux kernel
            // exhibits: a MAP_FIXED mmap inside the brk region implicitly
            // shrinks the brk to just below the mmap'd area, and any
            // future brk() growth must start above the mmap'd region.
            if ((flags & BIFROST_MAP_FIXED) && addr >= brk_start_ && addr < brk_) {
                uint64_t mmap_end = addr + length;
                if (mmap_end > brk_) {
                    // The mmap'd region extends past the current brk —
                    // push brk_ forward to cover it. (Note: this does
                    // NOT match kernel semantics exactly — the kernel
                    // would shrink brk_ to addr. But musl tracks its
                    // own ctx.brk separately and re-extends it via
                    // brk(new) calls, so pushing forward is safer
                    // because it avoids losing pages that musl might
                    // still reference.)
                    std::lock_guard<std::mutex> g(brk_mu_);
                    brk_ = mmap_end;
                }
            }
            // MAP_FIXED replaces any existing user mapping in the requested
            // range atomically (see Memory::mmap_fixed_replace). For an
            // interior overlap the old split-off code left stale
            // allocations/pages live, and a later reuse/zero treated part
            // of a live object as reclaimed space (vkQuake surfaces array
            // -> "AllocBlock: full").
            //
            // brk/map_range memory is intentionally not in allocations_, so
            // the helper preserves the special brk carve-out above while
            // making fixed mappings over normal mmap allocations Linux-like.
            // Protection controls access, not the new mapping's contents.
            // Anonymous replacements must be zeroed even for PROT_NONE;
            // file-backed replacements must preload before protection applies.
            // MAP_NORESERVE (0x4000 on AArch64 asm-generic — NOT 0x40!)
            // / PROT_NONE mappings are VIRTUAL reservations on real
            // Linux — they cost no memory until touched. Route them
            // through the lazy path: no eager zeroing and no
            // MAX_MMAP_LENGTH cap. vkQuake's mimalloc reserves
            // GiB-scale arenas this way.
            uint64_t mapped;
            if (flags & BIFROST_MAP_FIXED) {
                emu.fds().invalidate_device_mappings(addr, length);
                mapped = mem_.mmap_fixed_replace(addr, length, virt_reserve, true, initial_prot);
                if (mapped != 0) emu.invalidate_jit_range(addr, length, CodeInvalidation::Map);
            } else {
                // An ordinary hint never replaces live memory. ART probes
                // the low address space for its compressed-reference heap;
                // always ignoring its hints makes that search spin when the
                // default mmap cursor has already moved above 4 GiB.
                mapped = 0;
                uint64_t preferred = addr & ~Memory::PAGE_MASK;
                if (preferred >= Memory::PAGE_SIZE && preferred <= UINT64_MAX - length) {
                    std::lock_guard<std::mutex> brk_lock(brk_mu_);
                    if (!(preferred < brk_ && brk_start_ < preferred + length)) {
                        mapped = mem_.mmap_hint(preferred, length, virt_reserve, initial_prot);
                    }
                }
                if (!mapped) mapped = mem_.mmap_alloc(length, 0, virt_reserve, initial_prot);
            }
            // mmap_alloc returns 0 on failure (size cap, invalid range, or OOM page-limit). That 0 would read as a successful
            // mapping at address 0 (musl treats only -1/MAP_FAILED as failure, so mallocng would build its arena there and free()
            // would crash with BRK #1000), so it is translated to a negative errno, which the guest sees as MAP_FAILED.
            if (mapped == 0) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM)));
                return 0;
            }
             if (sys_dbg().trace_mmap) {
                fprintf(stderr, "[mmap(pc=0x%llx addr=0x%llx, len=%lu, prot=%lu, flags=0x%llx, fd=%lld, off=%llu) → 0x%llx] from %s\n",
                        (unsigned long long)cpu.pc,
                        (unsigned long long)addr,
                        (unsigned long)length,
                        (unsigned long)prot,
                        (unsigned long long)flags,
                        (long long)(int64_t)a4,
                        (unsigned long long)a5,
                        (unsigned long long)mapped,
                        describe_guest_address(emu, cpu.regs[30]).c_str());
            }
            // Keep private file mappings backed by the file too: a later
            // MADV_DONTNEED must restore file bytes, not anonymous zeros.
            if (file_backed) {
                const int error = mem_.map_file(mapped, length, shared_memory.fd >= 0 ? shared_memory.fd
                    : resolve_host_fd(emu, static_cast<int>(a4)), file_offset, prot, flags & 1);
                if (error) {
                    mem_.untrack_allocation(mapped, length);
                    emu.invalidate_jit_range(mapped, length, CodeInvalidation::Unmap);
                    ret_host(static_cast<uint64_t>(-static_cast<int64_t>(error)));
                    return 0;
                }
                if (shared_memory.fd < 0 && graphics_.ready() && graphics_.owns_fd(static_cast<int>(a4)))
                    graphics_.set_guest_fb_addr(mapped);
            }
            int protection_error = ENOMEM;
            if (!mem_.mprotect_guest(mapped, length, static_cast<uint8_t>(prot), &protection_error)) {
                mem_.untrack_allocation(mapped, length);
                emu.invalidate_jit_range(mapped, length, CodeInvalidation::Unmap);
                ret_host(static_cast<uint64_t>(-static_cast<int64_t>(protection_error)));
                return 0;
            }
            // munmap returns its range to the allocator before it drops the translations, so another
            // thread can be handed an address whose old code is still translated. A file mapping runs
            // without cache maintenance: drop the stale translations before the guest sees the address.
            if (!(flags & BIFROST_MAP_FIXED)) emu.invalidate_jit_range(mapped, length, CodeInvalidation::Map);
            ret_host(mapped);
            return 0;
        }
        case 215: { // munmap - reclaim the pages and address range
            // munmap unmaps the pages and returns the address range to the free list for reuse, so guest malloc/free churn
            // (an 18 MB chunk mesh every frame) does not march the heap pointer until mmap_alloc fails.
            if (sys_dbg().trace_mmap) {
                fprintf(stderr, "[munmap(0x%llx, %lu)]\n",
                        (unsigned long long)a0,
                        (unsigned long)a1);
            }
            // Linux requires a page-aligned base. Do not let the memory
            // helper round an invalid address down and free its live page.
            if (a0 & Memory::PAGE_MASK) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            // Linux rejects a wrapping length with -EINVAL (addr+len
            // overflow). Without this, the page rounding in
            // untrack_allocation could cover the entire address space and
            // free live mappings.
            if (a1 == 0 || a0 + a1 < a0) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            emu.fds().invalidate_device_mappings(a0, a1);
            mem_.untrack_allocation(a0, a1);
            // A thread that frees the page holding its own clear_child_tid
            // (a detached Bionic thread unmaps its stack and TLS, then
            // exits) must not write it afterwards: another thread can map
            // the same range before that thread's exit runs. Linux's
            // clear_child_tid store would then fail only while the range is
            // still unmapped.
            if (a1) {
                const uint64_t hi = (a0 + a1 + Memory::PAGE_MASK) & ~uint64_t(Memory::PAGE_MASK);
                const uint64_t tid_word = Memory::untagged_address(cpu.clear_child_tid);
                if (tid_word >= a0 && tid_word < hi) cpu.clear_child_tid = 0;
            }
            // Unmapped bytes are gone — drop JIT translations of the range
            // so a later reuse of these addresses can't run stale code.
            emu.invalidate_jit_range(a0, a1, CodeInvalidation::Unmap);
            ret_host(0);
            return 0;
        }
        case 226: { // mprotect
            if ((a0 & Memory::PAGE_MASK) || (a2 & ~uint64_t(7))) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            int device_error = emu.fds().protect_device_mappings(a0, a1, a2);
            if (device_error) { ret_host(static_cast<uint64_t>(device_error)); return 0; }
            int error = ENOMEM;
            if (!mem_.mprotect_guest(a0, a1, static_cast<uint8_t>(a2), &error)) {
                if (error == ENOMEM && a1 <= UINT64_MAX - a0) emu.invalidate_jit_range(a0, a1, CodeInvalidation::Protect);  // the part before a hole did change
                ret_host(static_cast<uint64_t>(-static_cast<int64_t>(error)));
                return 0;
            }
            if (a1) emu.invalidate_jit_range(a0, a1, CodeInvalidation::Protect);
            ret_host(0);
            return 0;
        }
        case 216: { // mremap(old_addr, old_size, new_size, flags, new_addr) — AArch64 216
            // musl's mallocng uses mremap in two places:
            //
            //   1. Growing a "big" (> ~128KB) malloc allocation when
            //      realloc() needs more space than the current mmap'd
            //      region. musl passes MREMAP_MAYMOVE here and is
            //      prepared for the address to change.
            //
            //   2. Growing the meta_area (the page holding mallocng
            //      metadata headers). Some musl versions also use
            //      mremap with MREMAP_MAYMOVE here; older versions
            //      fall back to a fresh mmap on failure.
            //
            // Growing in place is only valid when the pages after the region are free: map_range() on pages that are already
            // mapped is a no-op, so an mmap() placed right after the big allocation would leave musl believing it owns pages
            // that hold another allocation (silent corruption; sort.c broke at ~17K lines). Memory::mremap_grow() tracks every
            // mmap'd region and detects the collision: if growing in place would overlap a later allocation, the mapping moves
            // to a fresh region and the old data is copied, which musl handles correctly thanks to MREMAP_MAYMOVE.
            uint64_t old_addr = a0;
            uint64_t old_size = a1;
            uint64_t new_size = a2;
            constexpr uint64_t MAYMOVE = 1;
            constexpr uint64_t FIXED = 2;
            constexpr uint64_t DONTUNMAP = 4;
            const bool fixed = (a3 & FIXED) != 0;
            // mm/mremap.c vrm_implies_new_addr: DONTUNMAP also reads
            // new_address (as a hint), so it is validated like FIXED's.
            const bool new_addr = fixed || (a3 & DONTUNMAP);
            // MREMAP_DONTUNMAP requires MAYMOVE and an unchanged size.
            if ((a3 & DONTUNMAP) && (!(a3 & MAYMOVE) || old_size != new_size)) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            if ((a3 & ~(MAYMOVE | FIXED | DONTUNMAP)) || (old_addr & Memory::PAGE_MASK) ||
                !old_size || !new_size ||
                old_size > UINT64_MAX - Memory::PAGE_MASK ||
                new_size > UINT64_MAX - Memory::PAGE_MASK ||
                (fixed && !(a3 & MAYMOVE)) || (new_addr && (a4 & Memory::PAGE_MASK))) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            const uint64_t old_len = (old_size + Memory::PAGE_MASK) & ~Memory::PAGE_MASK;
            const uint64_t new_len = (new_size + Memory::PAGE_MASK) & ~Memory::PAGE_MASK;
            if (old_addr > UINT64_MAX - old_len ||
                (new_addr && (a4 > UINT64_MAX - new_len ||
                 (old_addr < a4 + new_len && a4 < old_addr + old_len)))) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            // Address zero cannot be mapped by Memory; do not confuse it
            // with the helper's sentinel for an unspecified destination.
            if (fixed && a4 == 0) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM)));
                return 0;
            }
            int device_error = emu.fds().protect_device_mappings(old_addr, old_len, 6);
            if (device_error) { ret_host(static_cast<uint64_t>(device_error)); return 0; }
            if (fixed) emu.fds().invalidate_device_mappings(a4, new_len);
            if (a3 & DONTUNMAP) {
                // Pages move; the old range stays mapped and becomes empty
                // (zero, or userfaultfd-missing). Used by ART's CMC GC.
                const bool covered = mem_.host_covers_missing();
                const int64_t moved = mem_.mremap_dontunmap(old_addr, old_len, fixed ? a4 : 0);
                if (covered && !mem_.host_covers_missing()) emu.require_jit_guards();
                if (moved > 0) {
                    emu.invalidate_jit_range(old_addr, old_len, CodeInvalidation::Remap);
                    emu.invalidate_jit_range(static_cast<uint64_t>(moved), old_len, CodeInvalidation::Remap);
                }
                ret_host(static_cast<uint64_t>(moved));
                return 0;
            }
            uint64_t result = mem_.mremap_grow(old_addr, old_size, new_size,
                (a3 & MAYMOVE) != 0, fixed ? a4 : 0);
            if (result == 0) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(mem_.is_mapped(old_addr, old_len) ? -ENOMEM : -EFAULT)));
                return 0;
            }
            // A move leaves stale bytes at the old range and fresh copies
            // at the new one — invalidate both so neither runs stale code.
            emu.invalidate_jit_range(old_addr, old_size, CodeInvalidation::Remap);
            if (result != old_addr) emu.invalidate_jit_range(result, new_size, CodeInvalidation::Remap);
            if (sys_dbg().trace_mmap) {
                fprintf(stderr, "[mremap(0x%llx, %lu → %lu) → 0x%llx]\n",
                        (unsigned long long)old_addr,
                        (unsigned long)old_size,
                        (unsigned long)new_size,
                        (unsigned long long)result);
            }
            ret_host(result);
            return 0;
        }
        case 227: { // msync(addr, length, flags) — AArch64 227
            int error = mem_.sync_shared(a0, a1, static_cast<int>(a2));
            ret_host(static_cast<uint64_t>(-static_cast<int64_t>(error)));
            return 0;
        }
        case 233: { // madvise
            if (sys_dbg().trace_madvise) {
                fprintf(stderr, "[madvise(0x%llx, %lu, %lld)]\n",
                        (unsigned long long)a0,
                        (unsigned long)a1, (long long)(int64_t)a2);
            }
            // Linux do_madvise: the page-rounded length must not wrap, and
            // neither may start + length. ART computes a negative length
            // when its stack bounds are wrong; applying it would discard
            // every page above the start address.
            const int advice = static_cast<int>(a2);
            const uint64_t madvise_len = (a1 + Memory::PAGE_MASK) & ~Memory::PAGE_MASK;
            // The advices of Linux 6.5, the kernel uname names. Its hardware poison pair (100, 101) needs privileges.
            const bool known = (advice >= 0 && advice <= 25 && !(advice >= 5 && advice <= 7)) || advice == 100 || advice == 101;
            if (!known || (a0 & Memory::PAGE_MASK) || (a1 && !madvise_len) ||
                a0 + madvise_len < a0) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            // MADV_DONTNEED (4): Linux discards the pages — the next
            // access refaults file data or anonymous zeros.
            // vkQuake's mimalloc decommits freed
            // segments this way and reuses them as initially-zero pages;
            // a no-op here kept stale data and shredded its heap
            // (AllocBlock: full). MADV_REMOVE (9) is not a hint either:
            // see Memory::madvise_remove. Other advices stay no-op.
            // Host pages do MADV_WIPEONFORK (18) and MADV_KEEPONFORK (19): crypto libraries rely on the first to never repeat
            // their random numbers in a forked child, so it must not be claimed and skipped.
            if (madvise_len == 0) { ret_host(0); return 0; }
            if (advice >= 100) { ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EPERM))); return 0; }
            if (advice == 18 || advice == 19) {
                ret_host(static_cast<uint64_t>(-static_cast<int64_t>(mem_.advise_fork(a0, madvise_len, advice == 18))));
                return 0;
            }
            if (advice == 4 /* MADV_DONTNEED */) {
                const bool covered = mem_.host_covers_missing();
                const int error = mem_.madvise_dontneed(a0, a1);
                if (covered && !mem_.host_covers_missing()) emu.require_jit_guards();
                emu.invalidate_jit_range(a0, a1, CodeInvalidation::Discard);
                if (error) { ret_host(static_cast<uint64_t>(-static_cast<int64_t>(error))); return 0; }
            } else if (advice == 9 /* MADV_REMOVE */) {
                const int error = mem_.madvise_remove(a0, madvise_len);
                emu.invalidate_jit_range(a0, madvise_len, CodeInvalidation::Discard);
                ret_host(static_cast<uint64_t>(-static_cast<int64_t>(error)));
                return 0;
            }
            // Linux works through the mapped parts first and then reports a hole.
            ret_host(mem_.mapped_length(a0, madvise_len) == madvise_len ? 0 : static_cast<uint64_t>(static_cast<int64_t>(-ENOMEM)));
            return 0;
        }
        case 228:   // mlock(addr, len)
        case 229:   // munlock(addr, len)
        case 284: { // mlock2(addr, len, flags)
            if (num == 284 && (a2 & 0xffffffffu & ~uint64_t(1))) { ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL))); return 0; }
            const uint64_t at = Memory::untagged_address(a0), start = at & ~Memory::PAGE_MASK;
            const uint64_t size = (a1 + (at & Memory::PAGE_MASK) + Memory::PAGE_MASK) & ~Memory::PAGE_MASK;
            if (start + size < start) { ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL))); return 0; }
            const auto mode = num == 229 ? Memory::PageLock::Unlock
                : num == 284 && (a2 & 1) ? Memory::PageLock::LockOnFault : Memory::PageLock::Lock;
            if (mode != Memory::PageLock::Unlock) {
                if (const int error = lock_limit_error(emu, size)) { ret_host(static_cast<int64_t>(-error)); return 0; }
            }
            ret_host(static_cast<uint64_t>(-static_cast<int64_t>(size ? mem_.lock_pages(start, size, mode) : 0)));
            return 0;
        }
        case 230:   // mlockall(flags)
        case 231: { // munlockall()
            constexpr uint64_t CURRENT = 1, FUTURE = 2, ONFAULT = 4;
            const uint64_t flags = a0 & 0xffffffffu;
            if (num == 230 && (!flags || (flags & ~(CURRENT | FUTURE | ONFAULT)) || flags == ONFAULT)) {
                ret_host(static_cast<uint64_t>(static_cast<int64_t>(-EINVAL)));
                return 0;
            }
            const auto mappings = mem_.mappings_snapshot();
            uint64_t total = 0;
            for (const auto& m : mappings) total += m.end - m.start;
            if (num == 230) {
                if (const int error = lock_limit_error(emu, flags & CURRENT ? total : 0)) { ret_host(static_cast<int64_t>(-error)); return 0; }
            }
            // MCL_FUTURE alone locks nothing here: the host's own form would lock the whole address window.
            if (num == 231 || (flags & CURRENT)) {
                const auto mode = num == 231 ? Memory::PageLock::Unlock
                    : flags & ONFAULT ? Memory::PageLock::LockOnFault : Memory::PageLock::Lock;
                for (const auto& m : mappings) (void)mem_.lock_pages(m.start, m.end - m.start, mode);
            }
            ret_host(0);
            return 0;
        }
        case 214: { // brk
            std::lock_guard<std::mutex> g(brk_mu_);
            if (a0 == 0) { ret_host(brk_); return 0; }
            if (a0 < brk_start_) { ret_host(brk_); return 0; }
            // The Linux kernel rounds the new break up to the page
            // boundary, so a guest that hands brk() an unaligned address
            // (e.g. musl's variadic syscall() wrapper passing a stale x0
            // for a no-arg brk(0) call) still gets a page-aligned break.
            // Returning the raw value here made brk(0) report an
            // unaligned break and broke test_brk once the heap/stack
            // moved into the low window.
            uint64_t new_brk = (a0 + Memory::PAGE_MASK) & ~Memory::PAGE_MASK;
            // extensions. The Linux kernel checks the new break against
            // RLIMIT_DATA and the available address space; without this
            // check, a buggy (or malicious) guest could request
            // brk(0xFFFFFFFFFFFFFFFF) and the emulator would try to
            // map_range() ~2^64 bytes, exhausting host memory or
            // hanging for minutes.
            //
            // We use a generous 1 GiB upper bound on the heap — way
            // more than any reasonable program needs, but small enough
            // to prevent runaway allocations. If a program legitimately
            // needs a bigger heap, it should use mmap() directly.
            constexpr uint64_t MAX_BRK_SIZE = 1ULL << 30;  // 1 GiB
            if (new_brk - brk_start_ > MAX_BRK_SIZE) {
                // Reject: return the current brk unchanged.
                ret_host(brk_);
                return 0;
            }
            // Keep the heap out of the stack region: a guest passing a
            // bogus (e.g. stack-relative) address must not let brk
            // shadow the stack pages. Linux likewise refuses brk growth
            // that would collide with the mmap/stack area.
            if (new_brk >= mem_.stack_top() - Memory::STACK_SIZE) {
                ret_host(brk_);
                return 0;
            }
            if (new_brk > brk_) {
                // A fixed guest mapping may have occupied the future brk
                // range since the previous break. Linux refuses to grow
                // across another VMA rather than merging the mappings.
                // Reserve atomically and reject ANY overlapping page, not
                // only a completely mapped range. This also serializes brk
                // growth with concurrent fixed mappings.
                uint64_t mapped = mem_.mmap_fixed_noreplace(brk_, new_brk - brk_,
                    false, Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE);
                if (mapped != brk_) {
                    ret_host(brk_);
                    return 0;
                }
            } else if (new_brk < brk_) {
                mem_.untrack_allocation(new_brk, brk_ - new_brk);
                emu.invalidate_jit_range(new_brk, brk_ - new_brk, CodeInvalidation::Unmap);
            }
            brk_ = new_brk;
            ret_host(brk_);
            return 0;
        }
        default:
            return SYSCALL_NOT_HANDLED;
    }
    return 0;
}
} // namespace arm64emu
