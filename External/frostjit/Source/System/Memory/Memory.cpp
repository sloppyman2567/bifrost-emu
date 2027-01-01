// Memory.cpp — guest memory as one host reservation.
//
// Guest address x lives at direct_window_ + x. Every mapping operation is a
// host operation on that reservation (mmap MAP_FIXED, mprotect, madvise)
// plus bookkeeping under mu_: vmas_ (the mapping index), allocations_ and
// free_ranges_ (placement and reuse), file_pages_ (private/shared file backings)
// and the per-page flag mirror read lock-free by check_access and the JIT.
// Guest storage is dense and keeps the host's transparent-huge-page setting; the
// sparse per-page flag mirror opts out (HostPagePolicy.hpp).
// Allocation.cpp places and frees mappings; Discard.cpp implements madvise,
// userfaultfd and MREMAP_DONTUNMAP; HostUserfault.cpp the host userfaultfd
// behind it.
#include "System/Memory/Memory.hpp"
#include "System/Memory/MemoryInternal.hpp"
#include "System/Core/CoreDebugFlags.hpp"
#include "System/Core/HostPagePolicy.hpp"
#include "System/Core/TranslationTimes.hpp"
#include <algorithm>
#include <atomic>
#include <cpuid.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
namespace arm64emu {
// A positive hint for shared_futex_word only. Low bits are permissions, 0x10/20
// are userfaultfd, 0x80 is PAGE_MAPPED. Mapping changes normally discard it.
static constexpr uint8_t PAGE_PRIVATE_FUTEX = 0x40;
// The page is in file_pages_, so its contents go when the file gets shorter (check_file_pages).
static constexpr uint8_t PAGE_FILE = 0x08;
static_assert(!((PAGE_PRIVATE_FUTEX | PAGE_FILE) & (Memory::GUEST_PAGE_MAPPED | Memory::GUEST_PAGE_UFFD_BITS | 7)));
static_assert(!(PAGE_PRIVATE_FUTEX & PAGE_FILE));
// The widest access of one guest instruction (LD4/ST4 of four Q registers). Anything longer is a host's bulk copy.
static constexpr size_t kMaxInstructionAccess = 64;
static UnmappedMemory lost_page(uint64_t at, bool write) {
    UnmappedMemory fault(at, write);
    fault.uffd = true;
    return fault;
}
static_assert(sizeof(std::atomic<uint8_t>) == sizeof(uint8_t),
              "JIT byte-loads the atomic guest page flags directly");

// BIFROST_WATCH=addr[:size] (hex): log every Memory::write overlapping the
// range with the current interp pc (heap wild-write hunt; use --no-jit so
// all guest stores flow through write()). Parsed once; a single cached
// branch when unset.
namespace {
thread_local uint64_t t_watch_pc = 0;
struct WatchRange {
    bool on = false;
    uint64_t lo = 0, hi = 0;
};
const WatchRange& watch_range() {
    static const WatchRange w = [] {
        WatchRange r;
        const char* s = getenv("BIFROST_WATCH");
        if (!s || !*s) return r;
        char* end = nullptr;
        uint64_t addr = strtoull(s, &end, 0);
        uint64_t size = 64;
        if (end && *end == ':') size = strtoull(end + 1, nullptr, 0);
        if (size == 0) size = 64;
        r.on = true;
        r.lo = addr;
        r.hi = addr + size;
        return r;
    }();
    return w;
}
// BIFROST_WRITE_TRACE_RANGE=lo:hi (hex): restrict the store log to one
// region. Parsed once; `on == false` means log every write.
const WatchRange& trace_range() {
    static const WatchRange w = [] {
        WatchRange r;
        const std::string& s = dbg().write_trace_range;
        if (s.empty()) return r;
        char* end = nullptr;
        uint64_t lo = strtoull(s.c_str(), &end, 0);
        uint64_t hi = ~0ull;
        if (end && *end == ':') hi = strtoull(end + 1, nullptr, 0);
        r.on = true;
        r.lo = lo;
        r.hi = hi;
        return r;
    }();
    return w;
}
}  // namespace
void Memory::note_interp_pc(uint64_t pc) { t_watch_pc = pc; }
// BIFROST_MEMSTATS=N: every N seconds print live allocation bytes, the
// cumulative alloc/free volume, RSS and the five largest live allocations.
// A steadily growing live total with flat RSS means the guest leaks; RSS
// growing alone means host-side retention.
std::atomic<uint64_t> g_memstats_cum_alloc{0}, g_memstats_cum_free{0};
void Memory::memstats_reporter(uint64_t period_secs) {
    uint64_t t = 0;
    while (true) {
        std::this_thread::sleep_for(
            std::chrono::seconds(static_cast<int64_t>(period_secs)));
        t += period_secs;
        {
            std::shared_lock<std::shared_mutex> g(mu_);
            uint64_t live_bytes = 0;
            // Top-5 largest live allocations (address, size MB).
            std::pair<uint64_t, uint64_t> top[5] = {};
            for (const auto& kv : allocations_) {
                live_bytes += kv.second;
                for (int i = 0; i < 5; i++) {
                    if (kv.second > top[i].second) {
                        for (int j = 4; j > i; j--) top[j] = top[j - 1];
                        top[i] = kv;
                        break;
                    }
                }
            }
            long rss_pages = 0;
            if (FILE* f = fopen("/proc/self/statm", "r")) {
                unsigned long tot = 0, res = 0;
                if (fscanf(f, "%lu %lu", &tot, &res) == 2)
                    rss_pages = static_cast<long>(res);
                fclose(f);
            }
            fprintf(stderr,
                    "[memstats] t=%llus live=%zu allocs %.1f MB "
                    "cum_alloc=%.1f MB cum_free=%.1f MB rss=%ld MB | top:",
                    (unsigned long long)t, allocations_.size(),
                    static_cast<double>(live_bytes) / (1024.0 * 1024.0),
                    static_cast<double>(
                        g_memstats_cum_alloc.load(std::memory_order_relaxed)) /
                        (1024.0 * 1024.0),
                    static_cast<double>(
                        g_memstats_cum_free.load(std::memory_order_relaxed)) /
                        (1024.0 * 1024.0),
                    rss_pages * 4 / 1024);
            for (int i = 0; i < 5; i++) {
                if (!top[i].second) break;
                fprintf(stderr, " [0x%llx +%.2fMB]",
                        (unsigned long long)top[i].first,
                        static_cast<double>(top[i].second) / (1024.0 * 1024.0));
            }
            fprintf(stderr, "\n");
        }
    }
}

Memory::Memory(bool start_reporter, uint64_t window_max) {
    // Reserve the largest guest address space the host grants, up to
    // window_max (a power of two, WINDOW_SIZE_MIN..WINDOW_SIZE_MAX). PROT_NONE +
    // MAP_NORESERVE costs only virtual address space (RLIMIT_AS still
    // counts it). The flag mirror is a lazily committed byte per page.
    // A readable header page for the JIT's fields (JIT_SOFTWARE_CHECKS_OFF and
    // below) precedes the window, WINDOW_GUARD_GAP of PROT_NONE apart from it.
    constexpr uint64_t lead = PAGE_SIZE + WINDOW_GUARD_GAP;
    for (uint64_t size = std::min(window_max, WINDOW_SIZE_MAX); size >= WINDOW_SIZE_MIN; size >>= 1) {
        void* window = ::mmap(nullptr, lead + size, PROT_NONE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (window == MAP_FAILED) continue;
        if (::mprotect(window, PAGE_SIZE, PROT_READ | PROT_WRITE) != 0) {
            ::munmap(window, lead + size);
            continue;
        }
        void* flags = ::mmap(nullptr, size / PAGE_SIZE, PROT_READ | PROT_WRITE,
                             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (flags == MAP_FAILED) {
            ::munmap(window, lead + size);
            continue;
        }
        // One byte per guest page, so scattered guest mappings touch scattered flag pages: under
        // THP=always each of those would cost 2 MiB.
        host_pages_no_huge(flags, size / PAGE_SIZE);
        direct_window_ = static_cast<uint8_t*>(window) + lead;
        jit_software_checks_ = new (direct_window_ + JIT_SOFTWARE_CHECKS_OFF)
            std::atomic<bool>(false);
        direct_page_flags_ = static_cast<std::atomic<uint8_t>*>(flags);
        std::memcpy(direct_window_ + JIT_PAGE_FLAGS_OFF, &direct_page_flags_, sizeof(direct_page_flags_));
        std::memcpy(direct_window_ + JIT_UNTAG_MASK_OFF, &DATA_ADDRESS_MASK, sizeof(DATA_ADDRESS_MASK));
        window_size_ = size;
        for (uint64_t width = 1; width <= JIT_WINDOW_LIMIT_MAX_WIDTH; ++width) {
            const uint64_t bound = size - width + 1;  // size is at least 512 GiB
            std::memcpy(direct_window_ + jit_window_bound_off(width), &bound, sizeof(bound));
            std::memcpy(direct_window_ + jit_window_limit_off(width), &bound, sizeof(bound));
        }
        break;
    }
    if (!direct_window_)
        throw std::runtime_error(
            "cannot reserve the guest address space (needs at least 512 GiB "
            "of virtual address space; check `ulimit -v`)");
    // ASLR for the mmap base, PIE bias and stack top. BIFROST_NO_ASLR=1
    // pins all three (reproducible JIT/interpreter trace comparison).
    mmap_next_ = MMAP_BASE_MIN + random_offset(MMAP_BASE_MAX - MMAP_BASE_MIN);
    pie_base_ = PIE_BASE_MIN + random_offset(PIE_JITTER);
    stack_top_ = STACK_TOP - random_offset(STACK_JITTER);
    if (getenv("BIFROST_MEMGUARD")) {
        fprintf(stderr, "[memguard] window=%p size=0x%llx stack_top=0x%llx\n",
                static_cast<void*>(direct_window_),
                (unsigned long long)window_size_,
                (unsigned long long)stack_top_);
    }
    if (start_reporter) {
        if (const char* ms = getenv("BIFROST_MEMSTATS")) {
            uint64_t period = strtoull(ms, nullptr, 10);
            if (period == 0) period = 5;
            std::thread(&Memory::memstats_reporter, this, period).detach();
        }
    }
}

bool Memory::aslr_disabled() {
    static const bool disabled = getenv("BIFROST_NO_ASLR") != nullptr;
    return disabled;
}

uint64_t Memory::random_offset(uint64_t range) {
    if (aslr_disabled() || range == 0) return 0;
    uint64_t npages = range / PAGE_SIZE;
    if (npages == 0) return 0;
    int fd = ::open("/dev/urandom", O_RDONLY);
    uint64_t entropy = 0;
    if (fd >= 0) {
        ssize_t n = ::read(fd, &entropy, sizeof(entropy));
        ::close(fd);
        if (n != sizeof(entropy)) entropy = 0;
    }
    if (entropy == 0) {
        // Fallback: use the address of a stack variable as entropy
        // (urandom unavailable — chroot/container). Better than a
        // fully fixed layout; still page-aligned.
        uint64_t stack_addr = reinterpret_cast<uint64_t>(&fd);
        entropy = stack_addr ^ 0x5DEECE66DULL;
    }
    return (entropy % npages) * PAGE_SIZE;
}
Memory::~Memory() {
    release_host_userfault();
    if (direct_window_) ::munmap(direct_window_ - PAGE_SIZE - WINDOW_GUARD_GAP, PAGE_SIZE + WINDOW_GUARD_GAP + window_size_);
    if (direct_page_flags_) ::munmap(direct_page_flags_, window_size_ / PAGE_SIZE);
}
// A guest range must lie inside the reservation, above the NULL page and
// without wrapping.
bool Memory::is_valid_guest_range(uint64_t addr, uint64_t size) const {
    if (size == 0) return true;
    if (addr < NULL_PAGE_LIMIT) return false;
    if (addr >= window_size_ || size > window_size_ - addr) return false;
    return true;
}
bool Memory::set_direct_prot(uint64_t lo, uint64_t hi, int prot) const {
    if (lo >= hi || lo >= window_size_) return true;
    hi = std::min<uint64_t>(hi, window_size_);
    // The host never executes the reservation; the interpreter and JIT READ
    // guest code from it. Guest PROT_EXEC therefore maps to host PROT_READ.
    // Passing PROT_EXEC through made an execute-only guest mapping (legal
    // on AArch64, used by the Android framework) host execute-only on CPUs
    // with protection keys, so translating it SIGSEGV'd the emulator. Guest
    // reads of such pages succeed, as on the emulated CPU (effective_page_prot).
    int host = PROT_NONE;
    if (prot & (PROT_READ | PROT_EXEC)) host |= PROT_READ;
    if (prot & PROT_WRITE) host |= PROT_WRITE;
    return ::mprotect(direct_window_ + lo, hi - lo, host) == 0;
}
// ── vmas_: coalesced mapping index ─────────────────────────────────────
void Memory::split_vma_locked(uint64_t at) {
    mappings_changed_locked();
    auto it = vmas_.upper_bound(at);
    if (it == vmas_.begin()) return;
    --it;
    if (it->first >= at || it->second.end <= at) return;
    const Vma right{it->second.end, it->second.prot};
    it->second.end = at;
    vmas_.emplace(at, right);
}
void Memory::count_vma_locked(uint64_t lo, uint64_t hi, uint8_t prot, bool added) {
    const uint64_t pages = added ? (hi - lo) / PAGE_SIZE : 0 - (hi - lo) / PAGE_SIZE;
    vma_totals_.pages += pages;
    if (prot & GUEST_PROT_EXEC) vma_totals_.text += pages;
    else if (counts_as_data(prot)) vma_totals_.data += pages - (added ? 1 : -1) * shared_pages_locked(lo, hi);
}
uint64_t Memory::shared_pages_locked(uint64_t lo, uint64_t hi) const {
    if (shared_views_.empty()) return 0;
    uint64_t count = 0;
    for (auto page = file_pages_.lower_bound(lo / PAGE_SIZE); page != file_pages_.end() && page->first * PAGE_SIZE < hi; ++page)
        count += page->second.backing->shared;
    return count;
}
uint64_t Memory::shared_data_locked(uint64_t lo, uint64_t hi) const {
    uint64_t count = 0;
    auto vma = vmas_.upper_bound(lo);
    if (vma != vmas_.begin()) --vma;
    for (; vma != vmas_.end() && vma->first < hi; ++vma) {
        const uint64_t from = std::max(lo, vma->first), to = std::min(hi, vma->second.end);
        if (from < to && counts_as_data(vma->second.prot)) count += shared_pages_locked(from, to);
    }
    return count;
}
void Memory::erase_vma_locked(uint64_t lo, uint64_t hi) {
    if (lo >= hi) return;
    mappings_changed_locked();
    split_vma_locked(lo);
    split_vma_locked(hi);
    auto it = vmas_.lower_bound(lo);
    while (it != vmas_.end() && it->first < hi) {
        count_vma_locked(it->first, it->second.end, it->second.prot, false);
        it = vmas_.erase(it);
    }
}
uint64_t Memory::find_gap_locked(uint64_t from, uint64_t limit, uint64_t size) const {
    uint64_t cur = from;
    auto it = vmas_.upper_bound(cur);
    if (it != vmas_.begin()) {
        auto prev = std::prev(it);
        if (prev->second.end > cur) cur = prev->second.end;
    }
    while (cur < limit && size <= limit - cur) {
        if (it == vmas_.end() || it->first >= cur + size) return cur;
        cur = std::max(cur, it->second.end);
        ++it;
    }
    return 0;
}
bool Memory::range_mapped_locked(uint64_t lo, uint64_t hi) const {
    uint64_t cur = lo;
    auto it = vmas_.upper_bound(cur);
    if (it != vmas_.begin()) --it;
    while (cur < hi) {
        while (it != vmas_.end() && it->second.end <= cur) ++it;
        if (it == vmas_.end() || it->first > cur) return false;
        cur = std::min<uint64_t>(hi, it->second.end);
        ++it;
    }
    return true;
}
bool Memory::range_overlaps_locked(uint64_t lo, uint64_t hi) const {
    if (lo >= hi) return false;
    auto it = vmas_.lower_bound(lo);
    if (it != vmas_.begin() && std::prev(it)->second.end > lo) return true;
    return it != vmas_.end() && it->first < hi;
}
bool Memory::mapping_prot_at_locked(uint64_t addr, uint8_t& prot) const {
    auto it = vmas_.upper_bound(addr);
    if (it == vmas_.begin()) return false;
    --it;
    if (it->first > addr || it->second.end <= addr) return false;
    prot = it->second.prot & 7;
    return true;
}
void Memory::set_software_checks(bool on) {
    // Raised (gates, then flag) before the first page needs it; cleared in the
    // reverse order after the last one stopped needing it. Generated code reads
    // a gate (scalar accesses) or the flag (other emitters) before each access.
    auto* gates = reinterpret_cast<uint64_t*>(direct_window_ + JIT_WINDOW_LIMITS_OFF);
    const auto* bounds = reinterpret_cast<const uint64_t*>(direct_window_ + JIT_WINDOW_BOUNDS_OFF);
    if (on) {
        for (uint64_t i = 0; i < JIT_WINDOW_LIMIT_MAX_WIDTH; ++i) __atomic_store_n(&gates[i], 0, __ATOMIC_RELAXED);
        jit_software_checks_->store(true, std::memory_order_seq_cst);
    } else {
        jit_software_checks_->store(false, std::memory_order_release);
        for (uint64_t i = 0; i < JIT_WINDOW_LIMIT_MAX_WIDTH; ++i)
            __atomic_store_n(&gates[i], bounds[i], __ATOMIC_RELEASE);
    }
}
void Memory::set_page_flags_locked(uint64_t page, uint8_t flags) {
    auto& slot = direct_page_flags_[page];
    const uint8_t old = slot.load(std::memory_order_relaxed);
    const bool was = software_check_page(old);
    const bool now = software_check_page(flags);
    uffd_registered_pages_ += (flags & GUEST_PAGE_UFFD_REGISTERED) != 0;
    uffd_registered_pages_ -= (old & GUEST_PAGE_UFFD_REGISTERED) != 0;
    // Raised before the page needs it; generated code reads it right before
    // each access, as it reads the page flags themselves on the checked path.
    if (now && !was && software_check_pages_.fetch_add(1, std::memory_order_relaxed) == 0) {
        set_software_checks(true);
        software_check_activations_.fetch_add(1, std::memory_order_relaxed);
    }
    slot.store(flags, std::memory_order_release);
    if (was && !now && software_check_pages_.fetch_sub(1, std::memory_order_relaxed) == 1 &&
        !software_checks_sticky_)
        set_software_checks(false);
}
void Memory::set_mapping_locked(uint64_t lo, uint64_t hi, uint8_t prot,
                                bool combine, bool keep_uffd) {
    if (lo >= hi) return;
    mappings_changed_locked();
    if (!keep_uffd) disarm_host_userfault_locked(lo, hi);
    auto flags_for = [&](uint8_t old, uint8_t page_prot) {
        const uint8_t kept = old & (PAGE_FILE | (keep_uffd ? GUEST_PAGE_UFFD_BITS : 0));
        page_prot = effective_page_prot(page_prot);
        return static_cast<uint8_t>(page_prot ? (PAGE_MAPPED | kept | page_prot) : kept);
    };
    if (!combine) {
        if (!keep_uffd) (void)set_direct_prot(lo, hi, prot);
        if (prot) {
            for (uint64_t p = lo / PAGE_SIZE; p < hi / PAGE_SIZE; ++p)
                set_page_flags_locked(
                    p, flags_for(direct_page_flags_[p].load(std::memory_order_relaxed), prot));
        } else {
            // Only pages that had access carry flags; a PROT_NONE range costs
            // nothing for the parts that were already inaccessible. Those can
            // hold userfaultfd bits, which a new mapping does not inherit.
            const bool drop_uffd = !keep_uffd && uffd_tracking_.load(std::memory_order_acquire);
            auto it = vmas_.upper_bound(lo);
            if (it != vmas_.begin()) --it;
            for (; it != vmas_.end() && it->first < hi; ++it) {
                if ((!it->second.prot && !drop_uffd) || it->second.end <= lo) continue;
                const uint64_t a = std::max(lo, it->first), b = std::min(hi, it->second.end);
                for (uint64_t p = a / PAGE_SIZE; p < b / PAGE_SIZE; ++p)
                    set_page_flags_locked(
                        p, flags_for(direct_page_flags_[p].load(std::memory_order_relaxed), 0));
            }
        }
        erase_vma_locked(lo, hi);
        vmas_[lo] = Vma{hi, prot};
        count_vma_locked(lo, hi, prot, true);
    } else {
        // map_range: loader images and runtime regions. Overlapping ELF
        // segment pages receive the union of their permissions.
        uint64_t run_start = lo;
        uint8_t run_prot = 0;
        for (uint64_t p = lo / PAGE_SIZE; p < hi / PAGE_SIZE; ++p) {
            const uint64_t page_addr = p * PAGE_SIZE;
            uint8_t old_prot = 0;
            (void)mapping_prot_at_locked(page_addr, old_prot);
            const uint8_t next = static_cast<uint8_t>(old_prot | prot);
            set_page_flags_locked(
                p, flags_for(direct_page_flags_[p].load(std::memory_order_relaxed), next));
            if (page_addr == lo) {
                run_prot = next;
            } else if (next != run_prot) {
                (void)set_direct_prot(run_start, page_addr, run_prot);
                run_start = page_addr;
                run_prot = next;
            }
        }
        (void)set_direct_prot(run_start, hi, run_prot);
        split_vma_locked(lo);
        split_vma_locked(hi);
        uint64_t cur = lo;
        auto it = vmas_.lower_bound(lo);
        while (cur < hi) {
            if (it == vmas_.end() || it->first > cur) {
                const uint64_t gap_end = (it == vmas_.end())
                    ? hi : std::min<uint64_t>(hi, it->first);
                it = vmas_.emplace_hint(it, cur, Vma{gap_end, prot});
                count_vma_locked(cur, gap_end, prot, true);
                cur = gap_end;
                ++it;
            } else {
                count_vma_locked(it->first, it->second.end, it->second.prot, false);
                it->second.prot |= prot;
                count_vma_locked(it->first, it->second.end, it->second.prot, true);
                cur = std::min<uint64_t>(hi, it->second.end);
                ++it;
            }
        }
    }
    // Coalesce adjacent ranges with equal permissions.
    auto it = vmas_.lower_bound(lo);
    if (it != vmas_.begin()) --it;
    while (it != vmas_.end()) {
        auto next = std::next(it);
        if (next == vmas_.end() || next->first > hi) break;
        if (it->second.end == next->first && it->second.prot == next->second.prot) {
            it->second.end = next->second.end;
            vmas_.erase(next);
        } else {
            it = next;
        }
    }
}
void Memory::clear_mapping_locked(uint64_t lo, uint64_t hi) {
    hi = std::min(hi, window_size_);
    if (lo >= hi) return;
    disarm_host_userfault_locked(lo, hi);
    const bool track = uffd_tracking_.load(std::memory_order_acquire);
    auto it = vmas_.upper_bound(lo);
    if (it != vmas_.begin()) --it;
    for (; it != vmas_.end() && it->first < hi; ++it) {
        if (it->second.end <= lo) continue;
        const uint64_t a = std::max(lo, it->first), b = std::min(hi, it->second.end);
        // Registration bits can sit on PROT_NONE pages only once a
        // userfaultfd exists; otherwise those pages carry no flags.
        if (it->second.prot || track)
            for (uint64_t p = a / PAGE_SIZE; p < b / PAGE_SIZE; ++p)
                set_page_flags_locked(p, 0);
        reset_host_page_state(a, b);
        (void)set_direct_prot(a, b, PROT_NONE);
        // Above the low region, munmap returns the memory to the host. Low
        // pages stay resident and are zeroed on reuse (see memory.h).
        const uint64_t release = std::max(a, LOW_REGION_SIZE);
        if (release < b) (void)::madvise(direct_window_ + release, b - release, MADV_DONTNEED);
    }
    erase_vma_locked(lo, hi);
    for (auto g = guard_pages_.begin(); g != guard_pages_.end();) {
        const uint64_t at = *g * PAGE_SIZE;
        if (at >= lo && at < hi) g = guard_pages_.erase(g);
        else ++g;
    }
}
void Memory::zero_range_locked(uint64_t lo, uint64_t hi, bool noreserve) {
    hi = std::min(hi, window_size_);
    if (lo >= hi) return;
    disarm_host_userfault_locked(lo, hi);  // the memset below must not fault
    reset_host_page_state(lo, hi);
    // Low-region pages are zeroed eagerly: guests that fully rewrite large
    // buffers every frame would otherwise take a fault per page (a measured
    // 20x slower reuse). Above it, and for virtual reservations that can
    // span GiBs, discarding is cheaper and frees the memory.
    // Only for ranges a guest can plausibly rewrite each frame: a large reservation (ART's 512 MiB
    // heap, mapped at a hinted address) was fully touched and resident in every process at once,
    // though a guest uses a small part of it. Those are discarded lazily like high memory.
    constexpr uint64_t kEagerZeroMax = 16ULL * 1024 * 1024;
    uint64_t eager_end = noreserve || hi - lo > kEagerZeroMax ? lo : std::min(hi, LOW_REGION_SIZE);
    if (lo == eager_end && !noreserve && lo < hi && lo < LOW_REGION_SIZE)
        (void)set_direct_prot(lo, std::min(hi, LOW_REGION_SIZE), PROT_READ | PROT_WRITE);
    if (lo < eager_end) {
        (void)set_direct_prot(lo, eager_end, PROT_READ | PROT_WRITE);
        std::memset(direct_window_ + lo, 0, eager_end - lo);
    }
    const uint64_t lazy = std::max(lo, eager_end);
    if (lazy < hi) (void)::madvise(direct_window_ + lazy, hi - lazy, MADV_DONTNEED);
}
bool Memory::check_access(uint64_t addr, size_t size, uint8_t access) const {
    if (!(access & GUEST_PROT_EXEC)) addr = data_address(addr);
    if (size == 0) return false;
    uint64_t end;
    if (__builtin_add_overflow(addr, static_cast<uint64_t>(size), &end) ||
        end > window_size_) {
        const uint64_t at = addr < window_size_ ? window_size_ : addr;
        throw UnmappedMemory(at, (access & GUEST_PROT_WRITE) != 0);
    }
    const bool write = (access & GUEST_PROT_WRITE) != 0;
    uint8_t seen = 0;
    for (uint64_t p = addr / PAGE_SIZE; p < (end + PAGE_MASK) / PAGE_SIZE; ++p) {
        const uint64_t at = std::max(addr, p * PAGE_SIZE);
        uint8_t flags = direct_page_flags_[p].load(std::memory_order_acquire);
        if (!(flags & PAGE_MAPPED)) {
            // No access on this page: unmapped, mapped PROT_NONE, or the destination of a move that is still
            // running (mremap_dontunmap publishes it before it releases mu_).
            uint8_t prot = 0;
            bool mapped;
            {
                const auto g = lock_for_translation<std::shared_lock<std::shared_mutex>>(mu_, TranslationPart::GuestMemory);
                flags = direct_page_flags_[p].load(std::memory_order_acquire);
                mapped = mapping_prot_at_locked(at, prot);
            }
            if (!(flags & PAGE_MAPPED)) {
                if (mapped && access == 0) continue;
                throw UnmappedMemory(at, write, mapped);
            }
        }
        if (access && (flags & access) != access)
            throw UnmappedMemory(at, write, true);
        seen |= flags;
        if (__builtin_expect(flags & GUEST_PAGE_UFFD_MISSING, 0)) {
            if (flags & GUEST_PAGE_UFFD_REGISTERED) {
                // As the kernel's fault takes the mapping lock: a move sets the flags first, and until it ends another
                // CPU can still write the page through its old address. A handler let in now would copy the page
                // without that write.
                {
                    std::shared_lock<std::shared_mutex> g(mu_);
                    flags = direct_page_flags_[p].load(std::memory_order_acquire);
                }
                if ((flags & GUEST_PAGE_UFFD_BITS) != GUEST_PAGE_UFFD_BITS) {
                    --p;  // filled or unregistered meanwhile: check this page again
                    continue;
                }
                UnmappedMemory fault(at, write);
                fault.uffd = true;
                throw fault;
            }
            // Unregistered: Linux supplies a zero page; ours is zeroed. This runs
            // without mu_: a registration that lands meanwhile makes it a fault,
            // and the bit must not be cleared under it (set_page_flags_locked
            // counts that page).
            while (!direct_page_flags_[p].compare_exchange_weak(
                       flags, static_cast<uint8_t>(flags & ~GUEST_PAGE_UFFD_MISSING),
                       std::memory_order_acq_rel)) {
                if (!(flags & GUEST_PAGE_UFFD_MISSING)) break;
                if (flags & GUEST_PAGE_UFFD_REGISTERED) {
                    --p;  // registered meanwhile: check this page again, as above
                    break;
                }
            }
        }
    }
    return (seen & PAGE_FILE) != 0;
}
bool Memory::range_accessible(uint64_t addr, size_t size, uint8_t access) const {
    try {
        check_access(addr, size, access);
        return true;
    } catch (const UnmappedMemory&) {
        return false;
    }
}
// The guest can lose mapped pages without a mapping call: any process may shorten the file behind them. The host then
// raises SIGBUS for them, and only generated code has registered fault sites. These two are the C++ side's: the fault
// handler resumes a failed one at frost_host_access_failed, which returns 0.
extern "C" {
__attribute__((visibility("hidden"))) int frost_host_probe(const uint8_t* at);
__attribute__((visibility("hidden"))) int frost_host_copy(void* dst, const void* src, size_t n);
__attribute__((visibility("hidden"))) extern const char frost_host_copy_access[];
__attribute__((visibility("hidden"))) extern const char frost_host_access_failed[];
}
__asm__(R"(
    .pushsection .text
    .p2align 4
    .globl frost_host_probe
    .hidden frost_host_probe
    .type frost_host_probe, @function
frost_host_probe:
    .cfi_startproc
    movzbl (%rdi), %eax
    movl $1, %eax
    ret
    .cfi_endproc
    .size frost_host_probe, . - frost_host_probe
    .p2align 4
    .globl frost_host_copy, frost_host_copy_access, frost_host_access_failed
    .hidden frost_host_copy, frost_host_copy_access, frost_host_access_failed
    .type frost_host_copy, @function
frost_host_copy:
    .cfi_startproc
    movq %rdx, %rcx
frost_host_copy_access:
    rep movsb
    movl $1, %eax
    ret
frost_host_access_failed:
    xorl %eax, %eax
    ret
    .cfi_endproc
    .size frost_host_copy, . - frost_host_copy
    .popsection
)");
uintptr_t Memory::host_access_recovery(uintptr_t rip) {
    if (rip != reinterpret_cast<uintptr_t>(&frost_host_probe) &&
        rip != reinterpret_cast<uintptr_t>(frost_host_copy_access)) return 0;
    return reinterpret_cast<uintptr_t>(frost_host_access_failed);
}
void Memory::check_file_pages(uint64_t addr, size_t size, bool write) const {
    const uint64_t end = addr + size;
    for (uint64_t at = addr; at < end; at = (at | PAGE_MASK) + 1)
        if (!frost_host_probe(direct_window_ + at)) throw lost_page(at, write);
}
uint64_t Memory::usable_bytes(uint64_t addr, uint64_t size, uint8_t access) const {
    if (!size) return 0;
    try {
        if (!check_access(addr, size, access)) return size;
    } catch (const UnmappedMemory&) {}
    uint64_t good = 0;
    while (good < size) {
        const uint64_t step = std::min(size - good, PAGE_SIZE - ((addr + good) & PAGE_MASK));
        const uint8_t* page = guest_to_host_ptr(addr + good, access, step);
        if (!page || !frost_host_probe(page)) break;
        good += step;
    }
    return good ? good : size;
}
bool Memory::read_mapped_code(uint64_t addr, void* dst, size_t n) const {
    for (uint64_t at = addr; at < addr + n; at = (at | PAGE_MASK) + 1)
        if (!frost_host_probe(direct_window_ + at)) return false;
    std::memcpy(dst, direct_window_ + addr, n);
    return true;
}
void Memory::copy_file_pages(uint64_t addr, void* dst, const void* src, size_t n, bool write) const {
    if (frost_host_copy(dst, src, n)) return;
    check_file_pages(addr, n, write);  // names the page
    throw lost_page(addr, write);      // the file has grown back since
}
// ── File-backed mappings ──────────────────────────────────────────────
Memory::FileBacking::~FileBacking() {
    if (fd < 0) return;
    if (close_hook && *close_hook) (*close_hook)(fd); else ::close(fd);
}
// FNV-1a over a path; 0 (not yet computed) and 1 (kNoStableFile) are reserved.
static uint64_t path_hash(const std::string& path) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char c : path) { h ^= c; h *= 0x100000001b3ULL; }
    return h > 1 ? h : h + 2;
}
bool Memory::code_origin(uint64_t addr, CodeOrigin& out) const {
    const auto lock = lock_for_translation<std::shared_lock<std::shared_mutex>>(mu_, TranslationPart::GuestMemory);
    if (const FilePage* page = file_page_locked(addr)) {
        const FileBacking* backing = page->backing.get();
        if (!backing || backing->shared || backing->fd < 0) return false;
        uint64_t key = backing->path_key.load(std::memory_order_relaxed);
        if (key == 0) {
            char link[32], target[4096];
            std::snprintf(link, sizeof(link), "/proc/self/fd/%d", backing->fd);
            const ssize_t n = ::readlink(link, target, sizeof(target) - 1);
            const std::string path = n > 0 ? std::string(target, static_cast<size_t>(n)) : std::string();
            const bool stable = path.size() > 1 && path[0] == '/' && path.rfind("/memfd:", 0) != 0 &&
                path.find(" (deleted)") == std::string::npos;
            key = stable ? path_hash(path) : kNoStableFile;
            backing->path_key.store(key, std::memory_order_relaxed);
        }
        if (key == kNoStableFile) return false;
        out.file_key = key;
        out.file_offset = backing->file_offset + page->offset + (addr & PAGE_MASK);
        return true;
    }
    auto run = image_runs_.upper_bound(addr);
    if (run == image_runs_.begin()) return false;
    --run;
    if (addr >= run->second.end || !run->second.file || run->second.file->path.empty()) return false;
    out.file_key = path_hash(run->second.file->path);
    out.file_offset = run->second.offset + (addr - run->first);
    return true;
}
void Memory::drop_file_page_locked(FileBacking& backing) {
    if (!backing.shared || --backing.mapped_pages) return;
    auto [it, end] = shared_views_.equal_range(backing.key);
    for (; it != end; ++it) {
        if (it->second == &backing) {
            shared_views_.erase(it);
            return;
        }
    }
}

Memory::CodeRanges Memory::executable_aliases(uint64_t addr, uint64_t size) const {
    CodeRanges ranges;
    if (!may_have_aliases_.load(std::memory_order_acquire) || !size || addr >= window_size_) return ranges;
    const uint64_t end = addr + std::min(size, window_size_ - addr);
    const uint64_t page_number = addr / PAGE_SIZE;
    const bool one_page = page_number == (end - 1) / PAGE_SIZE;
    if (one_page && no_exec_alias_page_.load(std::memory_order_acquire) == page_number) return ranges;
    std::shared_lock lock(mu_);
    // Walk only file pages in the published range. In particular, a cache
    // line flush must not build a maps snapshot or stat every mapped file.
    for (auto src = file_pages_.lower_bound(addr / PAGE_SIZE);
         src != file_pages_.end() && src->first * PAGE_SIZE < end; ++src) {
        const auto& from = *src->second.backing;
        if (!from.shared) continue;
        const uint64_t page = src->first * PAGE_SIZE;
        const uint64_t first = std::max(addr, page);
        const uint64_t bytes = std::min(end, page + PAGE_SIZE) - first;
        const uint64_t offset = from.file_offset + src->second.offset + (first - page);
        auto [it, last] = shared_views_.equal_range(from.key);
        for (; it != last; ++it) {
            const auto* to = it->second;
            if (to == &from || offset < to->file_offset || offset - to->file_offset >= to->length) continue;
            const uint64_t alias = to->base + (offset - to->file_offset);
            // A hole can have been reused by unrelated code. Check the
            // live page and current permissions, including later mprotect.
            const auto* dst = file_page_locked(alias);
            if (!dst || dst->backing.get() != to ||
                !(direct_page_flags_[alias / PAGE_SIZE].load(std::memory_order_relaxed) & GUEST_PROT_EXEC)) continue;
            if (!ranges.empty() && ranges.back().first + ranges.back().second == alias)
                ranges.back().second += bytes;
            else
                ranges.emplace_back(alias, bytes);
        }
    }
    // File offsets, mapping boundaries and permissions are page aligned.
    // A miss for one byte therefore applies to the whole page.
    if (one_page && ranges.empty()) no_exec_alias_page_.store(page_number, std::memory_order_release);
    return ranges;
}
const Memory::FilePage* Memory::file_page_locked(uint64_t addr) const {
    auto it = file_pages_.find(addr / PAGE_SIZE);
    return it == file_pages_.end() ? nullptr : &it->second;
}
volatile uint32_t* Memory::shared_futex_word(uint64_t addr) const {
    // The kernel keys a shared futex by its page, so a tag does not make it another futex (a private
    // one is keyed by the address as passed, tag and all).
    addr = data_address(addr);
    if (addr % sizeof(uint32_t) || addr >= window_size_ || window_size_ - addr < sizeof(uint32_t))
        return nullptr;
    // Cache only a negative backing lookup, never a pointer or a positive
    // decision. Shared words still use the locked permission and alias checks.
    auto& flags = direct_page_flags_[addr / PAGE_SIZE];
    if (flags.load(std::memory_order_acquire) & PAGE_PRIVATE_FUTEX) return nullptr;
    std::shared_lock<std::shared_mutex> lock(mu_);
    const FilePage* page = file_page_locked(addr);
    if (!page || !page->backing || !page->backing->shared) {
        // A concurrent access can clear UFFD_MISSING without taking mu_.
        if (flags.load(std::memory_order_relaxed) & PAGE_MAPPED)
            flags.fetch_or(PAGE_PRIVATE_FUTEX, std::memory_order_release);
        return nullptr;
    }
    uint8_t prot = 0;
    if (!mapping_prot_at_locked(addr, prot) || !(prot & GUEST_PROT_READ)) return nullptr;
    return reinterpret_cast<volatile uint32_t*>(direct_window_ + addr);
}
void Memory::detach_file_locked(uint64_t lo, uint64_t hi) {
    mappings_changed_locked();
    forget_images_locked(lo, hi);
    // Restore anonymous storage before zero/reuse, rather than overwriting
    // a live file through a former MAP_SHARED alias. Adjacent file mappings are
    // replaced with one host mapping.
    auto it = file_pages_.lower_bound(lo / PAGE_SIZE);
    while (it != file_pages_.end() && it->first * PAGE_SIZE < hi) {
        const uint64_t addr = it->first * PAGE_SIZE;
        uint64_t end = addr + PAGE_SIZE;
        auto next = std::next(it);
        while (next != file_pages_.end() && next->first * PAGE_SIZE == end && end < hi) {
            end += PAGE_SIZE;
            ++next;
        }
        void* mapped = ::mmap(direct_window_ + addr, end - addr, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        if (mapped == MAP_FAILED) throw std::bad_alloc();
        vma_totals_.data += shared_data_locked(addr, end);  // no longer shared
        for (auto page = it; page != next; ++page) {
            drop_file_page_locked(*page->second.backing);
            direct_page_flags_[page->first].fetch_and(static_cast<uint8_t>(~PAGE_FILE), std::memory_order_release);
        }
        it = file_pages_.erase(it, next);
    }
}
// ── Mapping names (/proc/self/maps) ───────────────────────────────────
void Memory::forget_images_locked(uint64_t lo, uint64_t hi) {
    mappings_changed_locked();
    auto it = image_runs_.upper_bound(lo);
    if (it != image_runs_.begin() && std::prev(it)->second.end > lo) --it;
    while (it != image_runs_.end() && it->first < hi) {
        const uint64_t start = it->first;
        const ImageRun run = it->second;
        it = image_runs_.erase(it);
        if (start < lo) image_runs_[start] = ImageRun{lo, run.offset, run.file};
        if (run.end > hi) {
            image_runs_[hi] = ImageRun{run.end, run.offset + (hi - start), run.file};
            break;
        }
    }
}
void Memory::name_image(uint64_t addr, uint64_t size, uint64_t offset,
                        const FileIdentity& file) {
    const uint64_t lo = addr & ~PAGE_MASK;
    if (!size || addr > UINT64_MAX - size || addr - lo > offset) return;
    const uint64_t hi = (addr + size + PAGE_MASK) & ~PAGE_MASK;
    auto identity = std::make_shared<const FileIdentity>(file);
    std::unique_lock<std::shared_mutex> lock(mu_);
    forget_images_locked(lo, hi);
    image_runs_[lo] = ImageRun{hi, offset - (addr - lo), std::move(identity)};
}
Memory::MappingsSnapshot Memory::mappings_snapshot() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    {
        std::lock_guard<std::mutex> cache(snapshot_mu_);
        if (snapshot_generation_ == mappings_generation_) return snapshot_cache_;
    }
    // The kernel names a file mapping by the opened file, not the fd.
    std::unordered_map<const FileBacking*, std::shared_ptr<const FileIdentity>> files;
    // Every mmap of a file makes its own backing, so a file mapped in many pieces (an APK, an odex) has many
    // backings with one device and inode: they share one identity, and its path is read once.
    std::map<std::pair<uint64_t, uint64_t>, std::shared_ptr<const FileIdentity>> by_inode;
    auto backing_file = [&](const FileBacking* backing) {
        auto [it, fresh] = files.try_emplace(backing);
        if (fresh) {
            auto file = std::make_shared<FileIdentity>();
            struct stat st{};
            if (::fstat(backing->fd, &st) == 0) {
                file->dev = st.st_dev;
                file->inode = st.st_ino;
                auto known = by_inode.find({file->dev, file->inode});
                if (known != by_inode.end()) {
                    it->second = known->second;
                    return it->second;
                }
            }
            char link[32], target[4096];
            std::snprintf(link, sizeof(link), "/proc/self/fd/%d", backing->fd);
            const ssize_t n = ::readlink(link, target, sizeof(target));
            if (n > 0 && static_cast<size_t>(n) < sizeof(target)) file->path.assign(target, n);
            file->host_path = true;
            if (file->inode) by_inode.emplace(std::make_pair(file->dev, file->inode), file);
            it->second = std::move(file);
        }
        return it->second;
    };
    std::vector<MappingView> out;
    for (const auto& [vma_start, vma] : vmas_) {
        uint64_t at = vma_start;
        while (at < vma.end) {
            MappingView view;
            view.start = at;
            view.prot = vma.prot & 7;
            uint64_t end = vma.end;
            auto page = file_pages_.lower_bound(at / PAGE_SIZE);
            auto image = image_runs_.upper_bound(at);
            if (image != image_runs_.begin() && std::prev(image)->second.end > at) --image;
            if (page != file_pages_.end() && page->first * PAGE_SIZE == at) {
                const FileBacking* backing = page->second.backing.get();
                view.file = backing_file(backing);
                view.shared = backing->shared;
                view.offset = backing->file_offset + page->second.offset;
                end = at + PAGE_SIZE;
                for (auto next = std::next(page); next != file_pages_.end() &&
                         next->first * PAGE_SIZE == end && end < vma.end; ++next) {
                    const FileBacking* other = next->second.backing.get();
                    if (other->file_offset + next->second.offset != view.offset + (end - at) ||
                        other->shared != backing->shared) break;
                    if (other != backing) {
                        const auto file = backing_file(other);
                        if (file->dev != view.file->dev || file->inode != view.file->inode) break;
                    }
                    end += PAGE_SIZE;
                }
            } else {
                if (page != file_pages_.end()) end = std::min(end, page->first * PAGE_SIZE);
                if (image != image_runs_.end() && image->first <= at) {
                    view.file = image->second.file;
                    view.offset = image->second.offset + (at - image->first);
                    end = std::min(end, image->second.end);
                } else if (image != image_runs_.end()) {
                    end = std::min(end, image->first);
                }
            }
            view.end = end;
            // Linux merges neighbours with equal flags, file and offsets.
            if (!out.empty()) {
                MappingView& last = out.back();
                const bool same_file = last.file == view.file ||
                    (last.file && view.file && last.file->dev == view.file->dev &&
                     last.file->inode == view.file->inode && last.file->path == view.file->path);
                if (last.end == view.start && last.prot == view.prot &&
                    last.shared == view.shared && same_file &&
                    (!view.file || last.offset + (last.end - last.start) == view.offset)) {
                    last.end = view.end;
                    at = end;
                    continue;
                }
            }
            out.push_back(std::move(view));
            at = end;
        }
    }
    MappingsSnapshot built(std::make_shared<const std::vector<MappingView>>(std::move(out)));
    // Readers hold `mu_` shared, so the generation cannot move while this one is stored; two that raced to build
    // the same generation store equal lists.
    std::lock_guard<std::mutex> cache(snapshot_mu_);
    snapshot_cache_ = built;
    snapshot_generation_ = mappings_generation_;
    return built;
}
Memory::MappingTotals Memory::mapping_totals() const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return vma_totals_;
}
void Memory::page_kinds(uint64_t first_page, size_t count, uint8_t* kinds) const {
    std::shared_lock<std::shared_mutex> lock(mu_);
    uint64_t addr = first_page * PAGE_SIZE;
    auto vma = vmas_.upper_bound(addr);
    if (vma != vmas_.begin() && std::prev(vma)->second.end > addr) --vma;
    for (size_t i = 0; i < count; ++i, addr += PAGE_SIZE) {
        while (vma != vmas_.end() && vma->second.end <= addr) ++vma;
        if (vma == vmas_.end() || vma->first > addr) {
            // Unmapped: the whole gap up to the next mapping is the same.
            const uint64_t gap_end = vma == vmas_.end() ? UINT64_MAX : vma->first;
            size_t run = 1;
            while (i + run < count && addr + run * PAGE_SIZE < gap_end) ++run;
            std::memset(kinds + i, 0, run);
            i += run - 1;
            addr += (run - 1) * PAGE_SIZE;
            continue;
        }
        bool file = file_pages_.count(addr / PAGE_SIZE) != 0;
        if (!file) {
            auto image = image_runs_.upper_bound(addr);
            file = image != image_runs_.begin() && std::prev(image)->second.end > addr;
        }
        kinds[i] = file ? 2 : 1;
    }
}
int Memory::map_shared_file(uint64_t addr, uint64_t size, int fd,
                            uint64_t offset, uint8_t prot) {
    return map_file(addr, size, fd, offset, prot, true);
}
int Memory::map_file(uint64_t addr, uint64_t size, int fd,
                     uint64_t offset, uint8_t prot, bool shared) {
    return map_file_impl(addr, size, fd, offset, prot, shared, false);
}
bool Memory::map_fresh_shared(uint64_t addr, uint64_t size, int fd, uint64_t offset, uint8_t prot) {
    return map_file_impl(addr, size, fd, offset, prot, true, true) == 0;
}
int Memory::map_file_impl(uint64_t addr, uint64_t size, int fd, uint64_t offset,
                          uint8_t prot, bool shared, bool fresh) {
    if (!size || (addr & PAGE_MASK) || (offset & PAGE_MASK) ||
        size > UINT64_MAX - PAGE_MASK) return EINVAL;
    const uint64_t length = (size + PAGE_MASK) & ~PAGE_MASK;
    if (addr >= window_size_ || length > window_size_ - addr || offset > INT64_MAX - length)
        return EINVAL;
    if (fresh) {
        // Direct host pointers must not reach pages beyond EOF (SIGBUS). The
        // page that holds the last byte is safe: its tail reads as zeros.
        struct stat st{};
        if (::fstat(fd, &st)) return errno;
        if ((prot & ~7) || !S_ISREG(st.st_mode) || st.st_size < 0 ||
            offset + length > ((static_cast<uint64_t>(st.st_size) + PAGE_MASK) & ~PAGE_MASK)) return EINVAL;
    } else if (!is_valid_guest_range(addr, length)) return EINVAL;
    const int mode = ::fcntl(fd, F_GETFL);
    if (mode < 0) return errno;
    const bool writable = (mode & O_ACCMODE) != O_RDONLY;
    if ((mode & O_ACCMODE) == O_WRONLY ||
        (shared && (prot & GUEST_PROT_WRITE) && !writable)) return EACCES;
    auto owner = std::make_shared<FileBacking>();
    owner->fd = ::fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (owner->fd < 0) return errno;
    owner->close_hook = &file_close_hook_;
    if (shared) {
        struct stat st{};
        if (::fstat(owner->fd, &st)) return errno;
        owner->key = {st.st_dev, st.st_ino};
        owner->base = addr;
        owner->length = length;
    }
    owner->writable = writable;
    owner->shared = shared;
    owner->file_offset = offset;
    std::unique_lock<std::shared_mutex> lock(mu_);
    if (fresh) {
        if (range_overlaps_locked(addr, addr + length)) return EEXIST;
    } else if (!range_mapped_locked(addr, addr + length)) return EINVAL;
    int host_prot = 0;
    if (prot & (GUEST_PROT_READ | GUEST_PROT_EXEC)) host_prot |= PROT_READ;
    if (prot & GUEST_PROT_WRITE) host_prot |= PROT_WRITE;
    disarm_host_userfault_locked(addr, addr + length);
    // This is the sole place a shared file can replace private storage.
    // Invalidate before the host alias is visible. The writer owns mu_, so
    // a reader missing the hint cannot repopulate it until publication ends.
    if (shared) {
        for (uint64_t p = addr / PAGE_SIZE; p < (addr + length) / PAGE_SIZE; ++p) {
            auto& flags = direct_page_flags_[p];
            if (flags.load(std::memory_order_relaxed) & PAGE_PRIVATE_FUTEX)
                flags.fetch_and(static_cast<uint8_t>(~PAGE_PRIVATE_FUTEX), std::memory_order_release);
        }
    }
    void* alias = ::mmap(direct_window_ + addr, length, host_prot,
                         (shared ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED,
                         fd, static_cast<off_t>(offset));
    if (alias == MAP_FAILED) return errno;
    mappings_changed_locked();
    // Adjacent pages arrive in order. Keep the successor as the hint for
    // both fresh ranges and direct replacements of an existing file alias.
    vma_totals_.data += shared_data_locked(addr, addr + length);
    auto next = file_pages_.lower_bound(addr / PAGE_SIZE);
    for (uint64_t a = addr; a < addr + length; a += PAGE_SIZE) {
        if (next != file_pages_.end() && next->first == a / PAGE_SIZE)
            drop_file_page_locked(*next->second.backing);
        next = file_pages_.insert_or_assign(next, a / PAGE_SIZE, FilePage{owner, a - addr});
        direct_page_flags_[a / PAGE_SIZE].fetch_or(PAGE_FILE, std::memory_order_release);
        ++next;
    }
    if (shared) {
        owner->mapped_pages = length / PAGE_SIZE;
        if (shared_views_.contains(owner->key))
            may_have_aliases_.store(true, std::memory_order_release);
        shared_views_.emplace(owner->key, owner.get());
    }
    vma_totals_.data -= shared_data_locked(addr, addr + length);
    set_mapping_locked(addr, addr + length, prot, false);
    lock.unlock();
    if ((prot & GUEST_PROT_EXEC) && exec_map_hook_) exec_map_hook_(addr, length, fd, offset);
    return 0;
}
int Memory::sync_shared(uint64_t addr, uint64_t size, int flags) {
    if ((addr & PAGE_MASK) || (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) ||
        ((flags & MS_ASYNC) && (flags & MS_SYNC))) return EINVAL;
    if (size > UINT64_MAX - addr) return EINVAL;
    std::shared_lock<std::shared_mutex> lock(mu_);
    if (size == 0) return 0;
    if (addr >= window_size_) return ENOMEM;
    // The aliases are host MAP_SHARED mappings at the guest addresses, so
    // the host msync of the same range writes them back. A hole is reported
    // after what is mapped around it was written, as on Linux.
    if (::msync(direct_window_ + addr, std::min(size, window_size_ - addr), flags) < 0) return errno;
    return range_mapped_locked(addr, addr + size) ? 0 : ENOMEM;
}
void Memory::restore_anonymous(uint64_t addr, uint64_t size) {
    if (!size || (addr & PAGE_MASK) || addr >= window_size_) return;
    uint64_t end;
    if (__builtin_add_overflow(addr, size, &end) ||
        __builtin_add_overflow(end, PAGE_MASK, &end)) return;
    end = std::min<uint64_t>(end & ~PAGE_MASK, window_size_);
    std::unique_lock<std::shared_mutex> g(mu_);
    disarm_host_userfault_locked(addr, end);
    void* mapped = ::mmap(direct_window_ + addr, end - addr, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    if (mapped == MAP_FAILED) throw std::bad_alloc();
}
bool Memory::map_device_readonly(uint64_t addr, uint64_t size, int host_fd) {
    if (!size || (addr & PAGE_MASK) || (size & PAGE_MASK)) return false;
    return map_shared_file(addr, size, host_fd, 0, GUEST_PROT_READ) == 0;
}
bool Memory::mprotect_guest(uint64_t addr, uint64_t size, uint8_t prot, int* error) {
    if (error) *error = ENOMEM;
    if ((addr & PAGE_MASK) || (prot & ~uint8_t(7))) return false;
    if (size == 0) return true;
    uint64_t end;
    if (__builtin_add_overflow(addr, size, &end) ||
        __builtin_add_overflow(end, PAGE_MASK, &end)) return false;
    end &= ~PAGE_MASK;
    if (end <= addr || end > window_size_) return false;
    uint64_t mapped = addr;  // up to a hole: what is before it changes all the same, as on Linux
    {
        std::shared_lock<std::shared_mutex> lock(mu_);
        auto vma = vmas_.upper_bound(addr);
        if (vma != vmas_.begin()) --vma;
        for (; mapped < end && vma != vmas_.end() && vma->first <= mapped && vma->second.end > mapped; ++vma)
            mapped = std::min(end, vma->second.end);
    }
    if (mapped == addr) return false;
    if (!protect_range(addr, mapped, prot, error)) return false;
    return mapped == end;
}
bool Memory::protect_range(uint64_t addr, uint64_t end, uint8_t prot, int* error) {
    std::unique_lock<std::shared_mutex> g(mu_);
    if (!range_mapped_locked(addr, end)) return false;
    if (prot & GUEST_PROT_WRITE) {
        for (auto it = file_pages_.lower_bound(addr / PAGE_SIZE);
             it != file_pages_.end() && it->first < end / PAGE_SIZE; ++it) {
            if (it->second.backing->shared && !it->second.backing->writable) {
                if (error) *error = EACCES;
                return false;
            }
        }
    }
    // A sealed shared fd can reject write access even when opened read/write.
    // The host may have changed a prefix before failing. Restore each original
    // run before returning with the old guest flags and mapping index.
    if (!set_direct_prot(addr, end, prot)) {
        if (error) *error = errno;
        auto it = vmas_.upper_bound(addr);
        if (it != vmas_.begin()) --it;
        for (; it != vmas_.end() && it->first < end; ++it)
            (void)set_direct_prot(std::max(addr, it->first), std::min(end, it->second.end), it->second.prot);
        return false;
    }
    set_mapping_locked(addr, end, prot, false, /*keep_uffd=*/true);
    return true;
}
bool Memory::map_fresh(uint64_t addr, uint64_t size, uint8_t prot) {
    if (!size || ((addr | size) & PAGE_MASK) || (prot & ~7) ||
        addr >= window_size_ || size > window_size_ - addr) return false;
    const uint64_t end = addr + size;
    std::unique_lock<std::shared_mutex> g(mu_);
    if (range_overlaps_locked(addr, end)) return false;
    // Low pages normally stay resident after unmap. Discard their old
    // contents before publishing a fresh mapping, including PROT_NONE.
    if (::madvise(direct_window_ + addr, size, MADV_DONTNEED) != 0 ||
        !set_direct_prot(addr, end, prot)) return false;
    set_mapping_locked(addr, end, prot, false, /*keep_uffd=*/true);
    return true;
}
bool Memory::map_range(uint64_t addr, uint64_t size) {
    if (size == 0) return true;
    uint64_t end;
    if (__builtin_add_overflow(addr, size, &end) || end > UINT64_MAX - PAGE_MASK)
        return false;
    const uint64_t map_lo = addr & ~PAGE_MASK;
    const uint64_t map_hi = (end + PAGE_MASK) & ~PAGE_MASK;
    if (map_hi > window_size_) return false;
    std::unique_lock<std::shared_mutex> g(mu_);
    set_mapping_locked(map_lo, map_hi, GUEST_PROT_READ | GUEST_PROT_WRITE, true);
    if (map_hi > LOW_REGION_SIZE) high_next_ = std::max(high_next_, map_hi);
    const uint64_t stack_bottom = stack_top_ - STACK_SIZE;
    if (map_lo < stack_bottom && map_hi > mmap_next_)
        mmap_next_ = map_hi;
    return true;
}
bool Memory::is_mapped(uint64_t addr, uint64_t size) const {
    if (size == 0) return true;
    return range_accessible(addr, size, 0);
}
void Memory::write(uint64_t addr, const void* src, size_t n) {
    addr = data_address(addr);
    if (n == 0) return;
    const bool file = check_ordered_access(addr, n, GUEST_PROT_WRITE);
    if (file && n <= kMaxInstructionAccess) check_file_pages(addr, n, true);
    record_write(addr, src, n);
    uint8_t* dst = direct_window_ + addr;
    if (file && n > kMaxInstructionAccess) return copy_file_pages(addr, dst, src, n, true);
    // A runtime-sized memcpy stores 2..32 bytes as overlapping head/tail
    // moves, so a register-sized guest store is written twice. The replay
    // can undo another CPU's write in between (a released lock reopened
    // after a native LSE swap took it). Store each element exactly once;
    // aligned elements are single-copy atomic as AArch64 requires.
    using U16 = uint16_t __attribute__((aligned(1), may_alias));
    using U32 = uint32_t __attribute__((aligned(1), may_alias));
    using U64 = uint64_t __attribute__((aligned(1), may_alias));
    switch (n) {
        case 2: *reinterpret_cast<volatile U16*>(dst) = *static_cast<const U16*>(src); return;
        case 4: *reinterpret_cast<volatile U32*>(dst) = *static_cast<const U32*>(src); return;
        case 8: *reinterpret_cast<volatile U64*>(dst) = *static_cast<const U64*>(src); return;
        case 16:
            reinterpret_cast<volatile U64*>(dst)[0] = static_cast<const U64*>(src)[0];
            reinterpret_cast<volatile U64*>(dst)[1] = static_cast<const U64*>(src)[1];
            return;
        default: std::memcpy(dst, src, n);
    }
}
void Memory::record_write(uint64_t addr, const void* src, size_t n) {
    // BIFROST_WATCH: attribute stores overlapping the watch range. Log the
    // first 8 bytes of the written value too — the heap-stomp hunt needs to
    // spot the offending VALUE (e.g. a negative extents 0xC700 or a shifted
    // handle), not just the address.
    {
        const WatchRange& wr = watch_range();
        // BIFROST_WATCH_VAL=0xc700: log any write whose first 8 bytes contain
        // the 16-bit value anywhere (the stomp that writes the corrupt
        // extents). Near-zero volume, so the run reaches the fault.
        static const uint32_t watch_val_ = []() -> uint32_t {
            const char* s = getenv("BIFROST_WATCH_VAL");
            return s ? static_cast<uint32_t>(strtoul(s, nullptr, 0)) : 0;
        }();
        bool val_match = false;
        if (watch_val_) {
            uint64_t vv = 0;
            size_t vn = n < 8 ? n : 8;
            std::memcpy(&vv, src, vn);
            for (size_t b = 0; b + 2 <= vn; b++)
                if (static_cast<uint16_t>(vv >> (b * 8)) == watch_val_) { val_match = true; break; }
        }
        // BIFROST_WATCH_BADEXT: value-agnostic extents/stomp hunt. With
        // BIFROST_JIT_SLOW_STORES=1 every store lands here, so flag any
        // 2-byte store of a value that could drive AllocBlock (|v| > 4096;
        // legitimate extents/texturemins for small maps are tiny).
        static const bool bad_ext_ = getenv("BIFROST_WATCH_BADEXT") != nullptr;
        bool bad_ext = false;
        if (bad_ext_ && n == 2) {
            int16_t sv;
            std::memcpy(&sv, src, 2);
            if (sv < -4096 || sv > 4096) bad_ext = true;
        }
        // n<=8 only by default: the heap-stomp hunt cares about scalar
        // stores (handles, extents, pointers); logging every large memcpy
        // drowns the trace. BIFROST_WATCH_TRAP widens to every width so the
        // offending store is caught regardless of size.
        const bool range_hit = wr.on && addr < wr.hi && addr + n > wr.lo;
        if (val_match || bad_ext || (range_hit && (n <= 8 || dbg().watch_trap))) {
            uint64_t v0 = 0;
            size_t vn = n < 8 ? n : 8;
            std::memcpy(&v0, src, vn);
            fprintf(stderr, "[watch] w 0x%llx n=%zu v=0x%llx pc=0x%llx\n",
                    (unsigned long long)addr, n,
                    (unsigned long long)v0,
                    (unsigned long long)t_watch_pc);
            fflush(stderr);
        }
        // BIFROST_WATCH_TRAP: stop dead at the first write into the watched
        // range. The guest pc has just been printed — that IS the stomping
        // store. Host SIGILL here is intentional (loud, unambiguous).
        if (range_hit && dbg().watch_trap) __builtin_trap();
    }
    // BIFROST_WRITE_TRACE=<path>: log every guest store (addr, size, tid,
    // guest pc, value). With an interpreter run plus BIFROST_JIT_SLOW_STORES
    // on a JIT run this is a COMPLETE store stream (JIT inline stores
    // bypass write() otherwise), so a clean-vs-bad differential localizes a
    // stomp to the exact writing instruction. BIFROST_WRITE_TRACE_RANGE=lo:hi
    // narrows the log to one region.
    static const int wt_fd = [] {
        if (dbg().write_trace.empty()) return -1;
        return ::open(dbg().write_trace.c_str(),
                      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    }();
    static thread_local const long wt_tid = wt_fd >= 0 ? ::syscall((long)186) : 0;
    if (wt_fd >= 0) {
        const WatchRange& tr = trace_range();
        if (!tr.on || (addr < tr.hi && addr + n > tr.lo)) {
            uint64_t v0 = 0;
            size_t vn = n < 8 ? n : 8;
            std::memcpy(&v0, src, vn);
            char rec[128];
            int len = snprintf(rec, sizeof(rec),
                               "w 0x%llx n=0x%zx t%ld pc=0x%llx v=0x%llx\n",
                               (unsigned long long)addr, n, wt_tid,
                               (unsigned long long)t_watch_pc,
                               (unsigned long long)v0);
            (void)::write(wt_fd, rec, len);
        }
    }
}
bool Memory::compare_exchange(uint64_t addr, uint64_t expected, uint64_t desired, unsigned width, uint64_t* observed) {
    addr = data_address(addr);
    if (check_access(addr, width, GUEST_PROT_READ | GUEST_PROT_WRITE)) check_file_pages(addr, width, true);
    bool stored = false;
#define CAS_WIDTH(T) { T old = static_cast<T>(expected); stored = __atomic_compare_exchange_n( \
        reinterpret_cast<T*>(direct_window_ + addr), &old, static_cast<T>(desired), \
        false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); if (observed) *observed = old; break; }
    switch (width) {
        case 1: CAS_WIDTH(uint8_t)
        case 2: CAS_WIDTH(uint16_t)
        case 4: CAS_WIDTH(uint32_t)
        case 8: CAS_WIDTH(uint64_t)
        default: throw EmuError("unsupported exclusive access width");
    }
#undef CAS_WIDTH
    if (stored) record_write(addr, &desired, width);
    return stored;
}
bool Memory::compare_exchange_16(uint64_t addr, uint64_t expected_lo, uint64_t expected_hi,
                                 uint64_t desired_lo, uint64_t desired_hi,
                                 uint64_t* observed) {
    addr = data_address(addr);
    if (check_access(addr, 16, GUEST_PROT_READ | GUEST_PROT_WRITE)) check_file_pages(addr, 16, true);
    // CMPXCHG16B is CPUID.01H:ECX[13]; the first x86-64 CPUs lack it.
    static const bool cx16 = [] {
        unsigned a = 0, b = 0, c = 0, d = 0;
        return __get_cpuid(1, &a, &b, &c, &d) && (c & bit_CMPXCHG16B);
    }();
    uint8_t* host = direct_window_ + addr;
    bool stored = false;
    if (cx16 && (addr & 15) == 0) {
        uint64_t lo = expected_lo, hi = expected_hi;
        __asm__ __volatile__("lock cmpxchg16b %0"
            : "+m"(*reinterpret_cast<unsigned __int128*>(host)), "+a"(lo), "+d"(hi), "=@ccz"(stored)
            : "b"(desired_lo), "c"(desired_hi)
            : "memory");
        // RDX:RAX hold the memory value whether or not the store happened.
        if (observed) { observed[0] = lo; observed[1] = hi; }
    } else {
        // No CMPXCHG16B, or a misaligned pair (its alignment fault is not
        // modelled): atomic only against other exclusive pairs.
        std::unique_lock<std::shared_mutex> g(mu_);
        auto* words = reinterpret_cast<uint64_t*>(host);
        const uint64_t lo = __atomic_load_n(&words[0], __ATOMIC_ACQUIRE);
        const uint64_t hi = __atomic_load_n(&words[1], __ATOMIC_ACQUIRE);
        if (observed) { observed[0] = lo; observed[1] = hi; }
        stored = lo == expected_lo && hi == expected_hi;
        if (stored) {
            __atomic_store_n(&words[0], desired_lo, __ATOMIC_RELEASE);
            __atomic_store_n(&words[1], desired_hi, __ATOMIC_RELEASE);
        }
    }
    if (stored) {
        const uint64_t desired[2] = {desired_lo, desired_hi};
        record_write(addr, desired, 16);
    }
    return stored;
}
void Memory::read(uint64_t addr, void* dst, size_t n) const {
    read_access(addr, dst, n, GUEST_PROT_READ);
}
// check_access for one access. When its second page has no access and its first one lies past a mapped file's end, the first
// page's fault counts, as on the JIT's direct path.
bool Memory::check_ordered_access(uint64_t addr, size_t n, uint8_t access) const {
    try {
        return check_access(addr, n, access);
    } catch (const UnmappedMemory& fault) {
        if (n <= kMaxInstructionAccess && fault.addr > addr) check_file_pages(addr, fault.addr - addr, access & GUEST_PROT_WRITE);
        throw;
    }
}
void Memory::read_access(uint64_t addr, void* dst, size_t n, uint8_t access) const {
    if (!(access & GUEST_PROT_EXEC)) addr = data_address(addr);
    if (n == 0) return;
    if (check_ordered_access(addr, n, access)) {
        if (n > kMaxInstructionAccess) return copy_file_pages(addr, dst, direct_window_ + addr, n, false);
        check_file_pages(addr, n, false);
    }
    std::memcpy(dst, direct_window_ + addr, n);
}
// ── Atomics ────────────────────────────────────────────────────────────
// Aligned words use a host atomic on the reservation itself, so they are
// coherent with JIT and interpreter stores to the same address. An
// unaligned word (std::atomic would be torn/UB there) is compared and
// written under mu_.
template <typename T>
static bool cas_in_window(uint8_t* host, std::shared_mutex& mu, uint64_t addr,
                          T expected, T desired) {
    if ((addr & (sizeof(T) - 1)) == 0) {
        auto* slot = reinterpret_cast<std::atomic<T>*>(host);
        return slot->compare_exchange_strong(expected, desired,
                                             std::memory_order_acq_rel);
    }
    std::unique_lock<std::shared_mutex> g(mu);
    T cur;
    std::memcpy(&cur, host, sizeof(T));
    if (cur != expected) return false;
    std::memcpy(host, &desired, sizeof(T));
    return true;
}
bool Memory::atomic_cas_32(uint64_t addr, uint32_t expected, uint32_t desired) {
    addr = data_address(addr);
    if (check_access(addr, sizeof(uint32_t), GUEST_PROT_READ | GUEST_PROT_WRITE)) check_file_pages(addr, sizeof(uint32_t), true);
    return cas_in_window(direct_window_ + addr, mu_, addr, expected, desired);
}
bool Memory::atomic_cas_64(uint64_t addr, uint64_t expected, uint64_t desired) {
    addr = data_address(addr);
    if (check_access(addr, sizeof(uint64_t), GUEST_PROT_READ | GUEST_PROT_WRITE)) check_file_pages(addr, sizeof(uint64_t), true);
    return cas_in_window(direct_window_ + addr, mu_, addr, expected, desired);
}
size_t Memory::page_count() const {
    std::shared_lock<std::shared_mutex> g(mu_);
    uint64_t bytes = 0;
    for (const auto& [lo, vma] : vmas_) bytes += vma.end - lo;
    return static_cast<size_t>(bytes / PAGE_SIZE);
}
} // namespace arm64emu
