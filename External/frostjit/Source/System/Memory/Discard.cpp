// Discard.cpp — page-content discard and fault handling: MADV_DONTNEED
// (anonymous zero and file refault), MADV_REMOVE (hole punching for shared
// file mappings), page locks and wipe-on-fork, userfaultfd registration/fill in SIGBUS mode, and
// MREMAP_DONTUNMAP moves (host page-table moves, with a copy fallback).
// Ranges emptied while registered are armed on the host (HostUserfault.cpp).
//
// See Source/System/Memory/AGENTS.md for the file-identity and
// userfaultfd contracts these paths must preserve.
#include "System/Memory/Memory.hpp"
#include "System/Memory/MemoryInternal.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <shared_mutex>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4  // linux/mman.h, Linux 5.7; glibc defines it from 2.32
#endif
namespace arm64emu {
int Memory::madvise_dontneed(uint64_t addr, uint64_t len) {
    if (len == 0) return 0;
    int error = 0;
    // Linux applies MADV_DONTNEED to whole pages: addr is page-aligned and
    // len is rounded upward.
    uint64_t start = addr & ~PAGE_MASK;
    uint64_t end;
    if (__builtin_add_overflow(addr, len, &end) ||
        __builtin_add_overflow(end, PAGE_MASK, &end)) end = UINT64_MAX & ~PAGE_MASK;
    else end &= ~PAGE_MASK;
    end = std::min(end, window_size_);
    std::unique_lock<std::shared_mutex> g(mu_);
    const bool track = uffd_tracking_.load(std::memory_order_acquire);
    const bool registered = track && uffd_registered_pages_;
    // Walk the mappings, not every page: a guest may pass an enormous len,
    // and Linux ignores unmapped holes inside the range.
    auto it = vmas_.upper_bound(start);
    if (it != vmas_.begin()) --it;
    for (; it != vmas_.end() && it->first < end; ++it) {
        if (it->second.end <= start) continue;
        const uint64_t a = std::max(start, it->first), b = std::min(end, it->second.end);
        if (registered && it->second.prot) claim_registered_locked(a, b);
        // Anonymous pages read back as zero, file pages refault
        // from the file: exactly the host semantics of the same call.
        if (::madvise(direct_window_ + a, b - a, MADV_DONTNEED) != 0 && errno == EINVAL) {
            error = EINVAL;  // locked pages
            continue;
        }
        if (!track || !it->second.prot) continue;
        // Discarded private pages become userfaultfd-missing. This runs under the exclusive lock over ranges of
        // hundreds of MiB (ART's GC), so file pages are skipped by walking file_pages_ alongside the pages (one
        // lookup per mapping, not a search per page: an app maps GiBs of files), and a page already missing is
        // left alone.
        auto file = file_pages_.lower_bound(a / PAGE_SIZE);
        for (uint64_t p = a / PAGE_SIZE; p < b / PAGE_SIZE; ++p) {
            while (file != file_pages_.end() && file->first < p) ++file;
            if (file != file_pages_.end() && file->first == p) continue;
            const uint8_t flags = direct_page_flags_[p].load(std::memory_order_relaxed);
            if (!(flags & GUEST_PAGE_UFFD_MISSING)) set_page_flags_locked(p, flags | GUEST_PAGE_UFFD_MISSING);
        }
    }
    return error;
}
uint64_t Memory::mapped_length(uint64_t addr, uint64_t size) const {
    uint64_t end;
    if (__builtin_add_overflow(addr, size, &end)) end = UINT64_MAX;
    std::shared_lock<std::shared_mutex> g(mu_);
    auto it = vmas_.upper_bound(addr);
    if (it != vmas_.begin()) --it;
    if (it != vmas_.end() && it->second.end <= addr) ++it;
    uint64_t at = addr;
    for (; at < end && it != vmas_.end() && it->first <= at; ++it) at = it->second.end;
    return std::min(at, end) - addr;
}
template <typename Fn> int Memory::for_mapped_parts(uint64_t addr, uint64_t size, Fn&& apply) {
    uint64_t end;
    if (__builtin_add_overflow(addr, size, &end)) return EINVAL;
    std::shared_lock<std::shared_mutex> g(mu_);
    host_page_state_.store(true, std::memory_order_relaxed);
    auto it = vmas_.upper_bound(addr);
    if (it != vmas_.begin()) --it;
    bool hole = false;
    uint64_t at = addr;
    for (; it != vmas_.end() && it->first < end; ++it) {
        if (it->second.end <= addr) continue;
        const uint64_t a = std::max(addr, it->first), b = std::min(end, it->second.end);
        hole |= a > at;
        at = b;
        if (apply(direct_window_ + a, b - a) != 0) return errno;
    }
    return hole || at < end ? ENOMEM : 0;
}
int Memory::lock_pages(uint64_t addr, uint64_t size, PageLock mode) {
    return for_mapped_parts(addr, size, [mode](uint8_t* host, uint64_t length) {
        if (mode == PageLock::Unlock) return ::munlock(host, length);
        if (mode == PageLock::Lock) return ::mlock(host, length);
        return static_cast<int>(::syscall(SYS_mlock2, host, length, 1 /* MLOCK_ONFAULT */));
    });
}
int Memory::advise_fork(uint64_t addr, uint64_t size, bool wipe) {
    return for_mapped_parts(addr, size, [wipe](uint8_t* host, uint64_t length) {
        return ::madvise(host, length, wipe ? MADV_WIPEONFORK : MADV_KEEPONFORK);
    });
}
void Memory::reset_host_page_state(uint64_t lo, uint64_t hi) {
    if (!host_page_state_.load(std::memory_order_relaxed)) return;
    (void)::munlock(direct_window_ + lo, hi - lo);
    (void)::madvise(direct_window_ + lo, hi - lo, MADV_KEEPONFORK);
}
int Memory::madvise_remove(uint64_t addr, uint64_t len) {
    if (!len) return 0;
    uint64_t end;
    if (__builtin_add_overflow(addr, len, &end)) return EINVAL;
    end = std::min(end, window_size_);
    std::shared_lock<std::shared_mutex> lock(mu_);
    // Adjacent pages of one file are punched with a single fallocate.
    const FileBacking* run = nullptr;
    uint64_t run_offset = 0, run_length = 0;
    auto punch = [&]() -> int {
        if (!run_length) return 0;
        const int result = ::fallocate(run->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                                       static_cast<off_t>(run_offset),
                                       static_cast<off_t>(run_length));
        run_length = 0;
        return result < 0 ? errno : 0;
    };
    // Linux stops at the first failing VMA after finishing the earlier ones.
    auto visit = [&](uint64_t at) -> int {
        const FilePage* page = file_page_locked(at);
        int error = 0;
        if (!page) error = EINVAL;
        else if (!page->backing->shared || !page->backing->writable) error = EACCES;
        if (error) {
            const int punched = punch();
            return punched ? punched : error;
        }
        const uint64_t offset = page->backing->file_offset + page->offset;
        if (run == page->backing.get() && run_offset + run_length == offset) {
            run_length += PAGE_SIZE;
            return 0;
        }
        if (int punched = punch()) return punched;
        run = page->backing.get();
        run_offset = offset;
        run_length = PAGE_SIZE;
        return 0;
    };
    // Walk the mapping list so holes cost nothing.
    int unmapped = 0;
    uint64_t at = addr;
    auto it = vmas_.upper_bound(at);
    if (it != vmas_.begin()) --it;
    while (at < end) {
        while (it != vmas_.end() && it->second.end <= at) ++it;
        if (it == vmas_.end() || it->first >= end) {
            unmapped = ENOMEM;
            break;
        }
        if (it->first > at) {
            unmapped = ENOMEM;
            at = it->first;
        }
        for (const uint64_t stop = std::min(end, it->second.end); at < stop; at += PAGE_SIZE)
            if (int error = visit(at)) return error;
    }
    if (int error = punch()) return error;
    return unmapped;
}
// ── userfaultfd ────────────────────────────────────────────────────────
namespace {
bool page_is_zero(const uint8_t* page) {
    // One test per cache line: the OR vectorizes, where testing each word does not.
    // ART's CMC GC scans whole pools here on every collection.
    const auto* words = reinterpret_cast<const uint64_t*>(page);
    for (size_t i = 0; i < Memory::PAGE_SIZE / sizeof(uint64_t); i += 8) {
        uint64_t any = 0;
        for (size_t j = 0; j < 8; ++j) any |= words[i + j];
        if (any) return false;
    }
    return true;
}
}  // namespace
void Memory::claim_registered_locked(uint64_t lo, uint64_t hi) {
    uint64_t run = hi;  // start of the registered run, hi when outside one
    for (uint64_t at = lo; at < hi; at += PAGE_SIZE) {
        const uint8_t flags = direct_page_flags_[at / PAGE_SIZE].load(std::memory_order_relaxed);
        if (flags & GUEST_PAGE_UFFD_REGISTERED) {
            set_page_flags_locked(at / PAGE_SIZE, flags | GUEST_PAGE_UFFD_MISSING);
            if (run == hi) run = at;
        } else if (run != hi) {
            arm_host_userfault_locked(run, at);
            run = hi;
        }
    }
    arm_host_userfault_locked(run, hi);
}
void Memory::enable_uffd_tracking() {
    if (uffd_tracking_.load(std::memory_order_acquire)) return;
    std::unique_lock<std::shared_mutex> g(mu_);
    // Without a readable page table, registration cannot tell a populated page
    // from a discarded one, so every access keeps the software checks.
    const int fd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    uint64_t entry;
    if (fd < 0 || ::pread(fd, &entry, sizeof(entry), 0) != sizeof(entry)) {
        software_checks_sticky_ = true;
        set_software_checks(true);
    }
    if (fd >= 0) ::close(fd);
    // A probe move of one page: Linux before 5.7 has no MREMAP_DONTUNMAP.
    bool moves = false;
    if (host_page_moves_.load(std::memory_order_relaxed)) {
        void* probe = ::mmap(nullptr, 2 * PAGE_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (probe != MAP_FAILED) {
            moves = ::mremap(probe, PAGE_SIZE, PAGE_SIZE, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP,
                             static_cast<uint8_t*>(probe) + PAGE_SIZE) != MAP_FAILED;
            ::munmap(probe, 2 * PAGE_SIZE);
        }
    }
    host_covers_missing_.store(moves && !software_checks_sticky_ && open_host_userfault_locked(), std::memory_order_release);
    uffd_tracking_.store(true, std::memory_order_release);
}
bool Memory::anonymous_page(uint64_t addr) const {
    std::shared_lock<std::shared_mutex> g(mu_);
    uint8_t prot = 0;
    return addr < window_size_ && !file_page_locked(addr) && mapping_prot_at_locked(addr, prot);
}
bool Memory::refresh_missing_locked(uint64_t lo, uint64_t hi, bool armed) {
    // A guest write gives a discarded page a host page-table entry: present
    // (bit 63) or swapped (bit 62) in /proc/self/pagemap
    // (Documentation/admin-guide/mm/pagemap.rst). The host's own entries are
    // not the guest's, though: a transparent huge page populates up to 511
    // untouched neighbours (seen in Umamusume, where ART's moving space then
    // read zeros instead of faulting). Those are all zero, so a page counts as
    // populated only with nonzero contents; one the guest touched but left
    // zero stays missing. A page without an entry is missing whether or not it
    // was ever discarded. /proc/self is opened per call: a descriptor kept
    // across fork would read the parent.
    int fd = -1;
    constexpr uint64_t kPresentOrSwapped = 3ull << 62;
    constexpr uint64_t kBatch = 512;
    uint64_t entries[kBatch];
    for (uint64_t p = lo / PAGE_SIZE; p < hi / PAGE_SIZE;) {
        if (fd < 0 && (fd = ::open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC)) < 0) return false;
        const uint64_t count = std::min(kBatch, hi / PAGE_SIZE - p);
        const uint64_t host_page = reinterpret_cast<uintptr_t>(direct_window_) / PAGE_SIZE + p;
        const ssize_t got = ::pread(fd, entries, count * sizeof(uint64_t),
                                    static_cast<off_t>(host_page * sizeof(uint64_t)));
        if (got != static_cast<ssize_t>(count * sizeof(uint64_t))) {
            ::close(fd);
            return false;
        }
        for (uint64_t i = 0; i < count; ++i) {
            const uint8_t flags = direct_page_flags_[p + i].load(std::memory_order_relaxed);
            // PAGE_MAPPED: the host page is readable (PROT_NONE pages are not).
            if (!(entries[i] & kPresentOrSwapped)) {
                if (!(flags & GUEST_PAGE_UFFD_MISSING)) set_page_flags_locked(p + i, flags | GUEST_PAGE_UFFD_MISSING);
            } else if ((flags & GUEST_PAGE_UFFD_MISSING) && (flags & PAGE_MAPPED)) {
                uint8_t* page = direct_window_ + (p + i) * PAGE_SIZE;
                if (!page_is_zero(page)) set_page_flags_locked(p + i, flags & ~GUEST_PAGE_UFFD_MISSING);
                else if (armed) (void)::madvise(page, PAGE_SIZE, MADV_DONTNEED);  // a host page there would not fault
            }
        }
        p += count;
    }
    if (fd >= 0) ::close(fd);
    return true;
}
int Memory::uffd_register(uint64_t addr, uint64_t len, bool registered) {
    uint64_t last;
    if (__builtin_add_overflow(addr, len, &last)) return -EINVAL;
    last = std::min(last, window_size_);
    std::unique_lock<std::shared_mutex> g(mu_);
    // Register anonymous VMAs present in the range; file backings are unsupported.
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    auto it = vmas_.upper_bound(addr);
    if (it != vmas_.begin()) --it;
    for (; it != vmas_.end() && it->first < last; ++it) {
        const uint64_t lo = std::max(addr, it->first), hi = std::min(last, it->second.end);
        if (lo >= hi) continue;
        auto shared = file_pages_.lower_bound(lo / PAGE_SIZE);
        if (shared != file_pages_.end() && shared->first < hi / PAGE_SIZE) return -EINVAL;
        ranges.emplace_back(lo, hi);
    }
    if (ranges.empty()) return -EINVAL;
    for (const auto& [lo, hi] : ranges) {
        if (!registered) disarm_host_userfault_locked(lo, hi);
        // Armed first: from here on only a fill can populate a page, so what pagemap says stays true.
        if (registered) {
            host_arming_.fetch_add(1, std::memory_order_acq_rel);
            const bool armed = arm_host_userfault_locked(lo, hi);
            if (!refresh_missing_locked(lo, hi, armed) && !software_checks_sticky_) {
                software_checks_sticky_ = true;
                set_software_checks(true);
                host_covers_missing_.store(false, std::memory_order_release);
            }
        }
        for (uint64_t p = lo / PAGE_SIZE; p < hi / PAGE_SIZE; ++p) {
            const uint8_t flags = direct_page_flags_[p].load(std::memory_order_relaxed);
            set_page_flags_locked(p, registered ? (flags | GUEST_PAGE_UFFD_REGISTERED)
                                                : (flags & ~GUEST_PAGE_UFFD_REGISTERED));
        }
        if (registered) host_arming_.fetch_sub(1, std::memory_order_acq_rel);
    }
    return 0;
}
void Memory::uffd_drop_registrations() {
    if (!uffd_tracking_.load(std::memory_order_acquire)) return;
    std::unique_lock<std::shared_mutex> g(mu_);
    close_host_userfault_locked();
    for (const auto& [lo, vma] : vmas_)
        for (uint64_t p = lo / PAGE_SIZE; p < vma.end / PAGE_SIZE; ++p)
            set_page_flags_locked(p, direct_page_flags_[p].load(std::memory_order_relaxed) &
                                         ~GUEST_PAGE_UFFD_REGISTERED);
}
bool Memory::fill_source_locked(uint64_t addr) {
    if (addr >= window_size_ || window_size_ - addr < PAGE_SIZE) return false;
    for (uint64_t p = addr / PAGE_SIZE; p <= (addr + PAGE_MASK) / PAGE_SIZE; ++p) {
        const uint8_t flags = direct_page_flags_[p].load(std::memory_order_acquire);
        if (!(flags & PAGE_MAPPED) || !(flags & GUEST_PROT_READ)) return false;
        if (flags & GUEST_PAGE_UFFD_MISSING) {
            if (flags & GUEST_PAGE_UFFD_REGISTERED) return false;
            set_page_flags_locked(p, flags & ~GUEST_PAGE_UFFD_MISSING);  // an ordinary zero page
        }
    }
    return true;
}
int64_t Memory::uffd_fill(uint64_t dst, uint64_t src, uint64_t len, bool copy) {
    if (!is_valid_guest_range(dst, len)) return -ENOENT;
    src = data_address(src);
    // The source is read under the same lock that installs it, as the kernel holds the mapping lock for both: bytes
    // read before another thread's move must not be installed after it.
    std::unique_lock<std::shared_mutex> g(mu_);
    // mm/userfaultfd.c validate_dst_vma: the whole destination must lie in
    // registered memory before anything is filled.
    for (uint64_t at = dst; at < dst + len; at += PAGE_SIZE) {
        const uint8_t flags = direct_page_flags_[at / PAGE_SIZE].load(
            std::memory_order_relaxed);
        uint8_t prot;
        if (!mapping_prot_at_locked(at, prot) || !(flags & GUEST_PAGE_UFFD_REGISTERED))
            return -ENOENT;
    }
    int64_t filled = 0;
    for (uint64_t at = dst; at < dst + len; at += PAGE_SIZE) {
        if (copy && !fill_source_locked(src + (at - dst))) return filled ? filled : -EFAULT;
        auto& slot = direct_page_flags_[at / PAGE_SIZE];
        const uint8_t flags = slot.load(std::memory_order_relaxed);
        if (!(flags & GUEST_PAGE_UFFD_MISSING))
            return filled ? filled : -EEXIST;  // page already present
        const uint8_t* from = copy ? direct_window_ + src + (at - dst) : nullptr;
        // An armed page is installed by the host kernel, whole and at once; writing it here would fault.
        const int installed = host_userfault_fill_locked(at, from);
        if (installed < 0) return filled ? filled : installed;
        if (!installed) {
            uint8_t prot = 0;
            (void)mapping_prot_at_locked(at, prot);
            if (!(prot & GUEST_PROT_WRITE))
                (void)set_direct_prot(at, at + PAGE_SIZE, PROT_READ | PROT_WRITE);
            if (from) std::memcpy(direct_window_ + at, from, PAGE_SIZE);
            else std::memset(direct_window_ + at, 0, PAGE_SIZE);
            if (!(prot & GUEST_PROT_WRITE))
                (void)set_direct_prot(at, at + PAGE_SIZE, prot);
        }
        // Release: a guard/check that sees the page present sees its bytes.
        set_page_flags_locked(at / PAGE_SIZE, slot.load(std::memory_order_relaxed) &
                                                  ~GUEST_PAGE_UFFD_MISSING);
        filled += PAGE_SIZE;
    }
    return filled;
}
void Memory::move_run_locked(uint64_t from, uint64_t to, uint64_t bytes, uint8_t prot, bool arm) {
    // The host move keeps each page's bytes and its run's host protection.
    if (host_page_moves_.load(std::memory_order_relaxed)) {
        if (::mremap(direct_window_ + from, bytes, bytes, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP,
                     direct_window_ + to) != MAP_FAILED) return;
        const int error = errno;
        // Kernels that unmap the destination before they refuse leave a hole there (mm/mremap.c mremap_to).
        if (::mmap(direct_window_ + to, bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED,
                   -1, 0) == MAP_FAILED) throw std::bad_alloc();
        (void)set_direct_prot(to, to + bytes, prot);
        if (error == EFAULT && bytes > PAGE_SIZE) {  // spans host mappings: each part lies in fewer of them
            const uint64_t half = bytes / PAGE_SIZE / 2 * PAGE_SIZE;
            move_run_locked(from, to, half, prot, arm);
            move_run_locked(from + half, to + half, bytes - half, prot, arm);
            return;
        }
    }
    host_covers_missing_.store(false, std::memory_order_release);  // a copy is not atomic to native code
    disarm_host_userfault_locked(from, from + bytes);  // the copy reads missing pages too
    const bool raise = !(prot & GUEST_PROT_WRITE) || !(prot & (GUEST_PROT_READ | GUEST_PROT_EXEC));
    if (raise) (void)set_direct_prot(from, from + bytes, PROT_READ | PROT_WRITE);
    (void)set_direct_prot(to, to + bytes, PROT_READ | PROT_WRITE);
    zero_range_locked(to, to + bytes, true);
    for (uint64_t at = 0; at < bytes; at += PAGE_SIZE)
        if (!page_is_zero(direct_window_ + from + at))
            std::memcpy(direct_window_ + to + at, direct_window_ + from + at, PAGE_SIZE);
    if (raise) (void)set_direct_prot(from, from + bytes, prot);
    (void)set_direct_prot(to, to + bytes, prot);
    if (arm) arm_host_userfault_locked(from, from + bytes);  // before the pages go
    // Private anonymous pages read back as zero, as after Linux's move.
    (void)::madvise(direct_window_ + from, bytes, MADV_DONTNEED);
}
int64_t Memory::mremap_dontunmap(uint64_t old_addr, uint64_t len, uint64_t fixed_addr) {
    // ART's CMC moves its heap into a from-space reservation placed anywhere.
    // Linux moves page tables (mm/mremap.c move_vma), so untouched pages cost
    // nothing on either side. The window is private anonymous host memory, so
    // each run of equal permissions is moved the same way by the host's own
    // MREMAP_DONTUNMAP: its cost follows the pages present, not the length,
    // and the old range stays mapped, so no host mapping can land in it.
    // A run the host refuses (a kernel before 5.7, a run spanning two host
    // VMAs) is copied instead: the destination is lazily zeroed first, so only
    // nonzero pages are copied, and the source is released with
    // MADV_DONTNEED. Scanning and copying held `mu_` for 16 ms per GiB of pool
    // plus the live data, a stall for every thread that maps memory.
    if (!len || !is_valid_guest_range(old_addr, len) ||
        (fixed_addr && !is_valid_guest_range(fixed_addr, len)))
        return -EINVAL;
    const uint64_t pages = len / PAGE_SIZE;
    std::vector<uint8_t> flags(pages), prots(pages);
    {
        // One walk of the mapping index and one file-page lookup, not a lookup
        // per page. The first offending page decides the error, as before.
        std::shared_lock<std::shared_mutex> g(mu_);
        const uint64_t end = old_addr + len;
        uint64_t hole = end;  // first page without a VMA (Linux: EFAULT)
        auto it = vmas_.upper_bound(old_addr);
        if (it != vmas_.begin()) --it;
        for (uint64_t at = old_addr; at < end;) {
            while (it != vmas_.end() && it->second.end <= at) ++it;
            if (it == vmas_.end() || it->first > at) {
                hole = at;
                break;
            }
            const uint64_t stop = std::min(end, it->second.end);
            std::fill(prots.begin() + (at - old_addr) / PAGE_SIZE,
                      prots.begin() + (stop - old_addr) / PAGE_SIZE,
                      static_cast<uint8_t>(it->second.prot & 7));
            at = stop;
        }
        const auto file = file_pages_.lower_bound(old_addr / PAGE_SIZE);
        const uint64_t first_file = file != file_pages_.end() && file->first < end / PAGE_SIZE
                                        ? file->first * PAGE_SIZE : end;
        if (hole < first_file) return -EFAULT;
        if (first_file < end) return -EINVAL;  // anonymous only
        for (uint64_t i = 0; i < pages; ++i)
            flags[i] = direct_page_flags_[old_addr / PAGE_SIZE + i].load(std::memory_order_relaxed);
    }
    const uint8_t first_prot = prots[0];
    // The destination's contents are not touched here: the host move replaces them in one step.
    const uint64_t dst = fixed_addr
        ? mmap_fixed_replace(fixed_addr, len, true, /*zero_contents=*/false, first_prot)
        : mmap_alloc(len, 0, true, first_prot);
    if (!dst) return -ENOMEM;
    std::unique_lock<std::shared_mutex> g(mu_);
    const bool track = uffd_tracking_.load(std::memory_order_acquire);
    // A registered range can fault as soon as its flags change below, and the thread's handler then reads the
    // destination at once (ART compacts linear alloc out of the shadow pool). So the destination shows no access
    // until its pages have arrived: such a read waits (check_access takes mu_) instead of returning what was there
    // before, which the handler would install. Only the flags hide it: lowering the host permissions could fault
    // emulator code that had already passed its check. Native code that skips the check gets there only through a
    // fault, and check_access reports none before the move is over.
    if (track && std::any_of(flags.begin(), flags.end(),
                             [](uint8_t f) { return (f & GUEST_PAGE_UFFD_REGISTERED) != 0; })) {
        for (uint64_t i = 0; i < pages; ++i) {
            const uint64_t page = dst / PAGE_SIZE + i;
            // Just mapped, so there is nothing to count and a plain store does (ART's pools are 262,144 pages);
            // the release store on the old range's flags below orders these before it.
            if (direct_page_flags_[page].load(std::memory_order_relaxed) & GUEST_PAGE_UFFD_BITS)
                set_page_flags_locked(page, 0);
            else
                direct_page_flags_[page].store(0, std::memory_order_relaxed);
        }
    }
    // Change host protection once per run of equal permissions, not four
    // times per page: ART remaps 512 MiB-1 GiB pools on every collection.
    // Host protection already matches each run's permissions, so read/write
    // runs need no change. A run is also uniform in registration.
    for (uint64_t run = 0; run < pages;) {
        const uint8_t prot = prots[run];
        const uint8_t registered = flags[run] & GUEST_PAGE_UFFD_REGISTERED;
        uint64_t run_end = run + 1;
        while (run_end < pages && prots[run_end] == prot &&
               (flags[run_end] & GUEST_PAGE_UFFD_REGISTERED) == registered)
            ++run_end;
        const uint64_t from = old_addr + run * PAGE_SIZE, to = dst + run * PAGE_SIZE;
        const uint64_t bytes = (run_end - run) * PAGE_SIZE;
        const uint8_t access = effective_page_prot(prot);
        // The old range keeps its permissions and registration, now empty. Its
        // flags change first: a thread that touches it during the move faults
        // as on Linux, where the moved-from range is empty at once, instead of
        // reading the zeros the host move leaves.
        for (uint64_t i = run; i < run_end; ++i)
            set_page_flags_locked((old_addr + i * PAGE_SIZE) / PAGE_SIZE,
                static_cast<uint8_t>((access ? (PAGE_MAPPED | access) : 0) |
                                     (flags[i] & GUEST_PAGE_UFFD_REGISTERED) |
                                     (track ? GUEST_PAGE_UFFD_MISSING : 0)));
        // The flags stop only threads that check from now on. The host registration faults one already past its
        // check, once the move has emptied the page.
        const bool arm = track && registered;
        if (arm) arm_host_userfault_locked(from, from + bytes);
        move_run_locked(from, to, bytes, prot, arm);
        // Publish the destination now its pages are there. The moved page keeps its permissions and a missing page
        // stays missing; the new VMA is not registered (no UFFD_FEATURE_EVENT_REMAP). Release order: a guard that
        // sees the page present sees its bytes.
        if (prot != first_prot) set_mapping_locked(to, to + bytes, prot, false);
        for (uint64_t i = run; i < run_end; ++i)
            set_page_flags_locked((dst + i * PAGE_SIZE) / PAGE_SIZE,
                static_cast<uint8_t>((access ? (PAGE_MAPPED | access) : 0) |
                                     (flags[i] & GUEST_PAGE_UFFD_MISSING)));
        run = run_end;
    }
    return static_cast<int64_t>(dst);
}
} // namespace arm64emu
