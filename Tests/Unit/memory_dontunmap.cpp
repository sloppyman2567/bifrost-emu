// ART's CMC GC moves its 512 MiB-1 GiB pools with MREMAP_DONTUNMAP on every collection, under the exclusive memory lock.
// The host's own page-table move must leave the same guest-visible state as the copy that hosts without it take (contents,
// permissions, userfaultfd bits on both ranges), and must not cost a scan of the pool: scanning and copying stalled every
// thread that maps memory for 25-30 ms per collection (Subway Surfers' render thread, through its GL buffer maps).
// Threads run while ART moves a pool, so a move must also never show them an empty page where Linux would not.
#include "System/Memory/Memory.hpp"
#include "Bifrost/Types.hpp"
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

#ifndef MREMAP_DONTUNMAP
#define MREMAP_DONTUNMAP 4
#endif

using namespace arm64emu;

static void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "memory_dontunmap: FAIL %s\n", what);
    std::exit(1);
}

constexpr uint64_t MiB = 1ULL << 20, PAGE = Memory::PAGE_SIZE;
constexpr uint64_t POOL = 1024 * MiB, LIVE = 64 * MiB, REGISTERED = 16 * MiB;
constexpr uint64_t READ_ONLY_AT = 128 * MiB, READ_ONLY_LEN = MiB;  // a read-only run in the middle of the pool

// The host permissions of the page at `p`, from the host's /proc/self/maps ("r-xp" -> "r-x").
static std::string host_perms(const void* p) {
    const auto at = reinterpret_cast<uintptr_t>(p);
    std::ifstream maps("/proc/self/maps");
    for (std::string line; std::getline(maps, line);) {
        std::istringstream in(line);
        std::string range, perms;
        in >> range >> perms;
        const auto dash = range.find('-');
        const uintptr_t lo = std::stoull(range.substr(0, dash), nullptr, 16);
        const uintptr_t hi = std::stoull(range.substr(dash + 1), nullptr, 16);
        if (at >= lo && at < hi) return perms.substr(0, 3);
    }
    return "";
}

struct Result {
    std::vector<uint8_t> heap_flags, from_flags;
    double ms = 0;
};

static Result run(bool host_moves) {
    Memory m(false, Memory::WINDOW_SIZE_MIN);
    m.set_host_page_moves(host_moves);
    m.enable_uffd_tracking();
    constexpr uint8_t rw = Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE;
    const uint64_t heap = m.mmap_alloc(POOL, 0, true, rw);
    const uint64_t from = m.mmap_alloc(POOL, 0, true, 0);  // ART's from-space is a PROT_NONE reservation
    check(heap && from, "allocate the pool and its from-space");
    // Live objects at the front, a page touched but left zero, and a page of data far out in the pool.
    for (uint64_t a = 0; a < LIVE; a += 64) m.store<uint64_t>(heap + a, a | 1);
    m.store<uint64_t>(heap + LIVE + PAGE, 0);
    m.store<uint64_t>(heap + POOL - PAGE, 0x5a5a);
    for (uint64_t a = READ_ONLY_AT; a < READ_ONLY_AT + READ_ONLY_LEN; a += PAGE) m.store<uint64_t>(heap + a, a);
    check(m.mprotect_guest(heap + READ_ONLY_AT, READ_ONLY_LEN, Memory::GUEST_PROT_READ), "make a run read-only");
    check(m.uffd_register(heap, REGISTERED, true) == 0, "register the front of the pool");

    const auto t0 = std::chrono::steady_clock::now();
    const int64_t moved = m.mremap_dontunmap(heap, POOL, from);
    Result r;
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(moved == static_cast<int64_t>(from), "the pool moves to the fixed from-space");

    const uint8_t* window = m.direct_window();
    bool contents = true;
    for (uint64_t a = 0; a < LIVE; a += 64) {
        const uint64_t want = a | 1;
        contents &= std::memcmp(window + from + a, &want, sizeof(want)) == 0;
    }
    uint64_t far = 0, ro = 0;
    std::memcpy(&far, window + from + POOL - PAGE, 8);
    std::memcpy(&ro, window + from + READ_ONLY_AT, 8);
    check(contents && far == 0x5a5a && ro == READ_ONLY_AT, "the from-space holds the pool's bytes");
    bool empty = true;
    for (uint64_t a = 0; a < LIVE + 2 * PAGE; a += PAGE) empty &= *reinterpret_cast<const uint64_t*>(window + heap + a) == 0;
    empty &= *reinterpret_cast<const uint64_t*>(window + heap + POOL - PAGE) == 0;
    check(empty, "the old range reads back empty");
    check(host_perms(window + from + READ_ONLY_AT) == "r--" && host_perms(window + heap + READ_ONLY_AT) == "r--",
          "the read-only run stays read-only on the host, at both addresses");
    check(host_perms(window + from) == "rw-", "the read-write run is writable at its new address");

    const std::atomic<uint8_t>* flags = m.direct_page_flags();
    for (uint64_t p = 0; p < POOL / PAGE; ++p) {
        r.heap_flags.push_back(flags[heap / PAGE + p].load());
        r.from_flags.push_back(flags[from / PAGE + p].load());
    }
    check(r.heap_flags[0] & Memory::GUEST_PAGE_UFFD_REGISTERED, "the old range keeps its registration");
    check(r.heap_flags[0] & Memory::GUEST_PAGE_UFFD_MISSING, "the old range is missing while tracking");
    check(!(r.from_flags[0] & Memory::GUEST_PAGE_UFFD_REGISTERED), "the new range is not registered");
    check(!(r.from_flags[READ_ONLY_AT / PAGE] & Memory::GUEST_PROT_WRITE), "the moved read-only run has no write access");
    return r;
}

constexpr uint8_t READ_WRITE = Memory::GUEST_PROT_READ | Memory::GUEST_PROT_WRITE;

// A userfaultfd handler reads the destination as soon as the old range faults, while the move may still be running
// (ART compacts linear alloc out of the shadow pool). The copy path holds the move open long enough to land inside it.
static void destination_during_move() {
    Memory m(false, Memory::WINDOW_SIZE_MIN);
    m.set_host_page_moves(false);
    m.enable_uffd_tracking();
    const uint64_t pool = m.mmap_alloc(LIVE, 0, true, READ_WRITE), shadow = m.mmap_alloc(LIVE, 0, true, READ_WRITE);
    for (uint64_t a = 0; a < LIVE; a += 64) m.store<uint64_t>(pool + a, a | 1);
    check(m.uffd_register(pool, LIVE, true) == 0, "register the pool for the reader");
    const uint64_t last = LIVE - PAGE;  // copied last
    uint64_t seen = 0;
    int64_t filled = 0;
    std::thread handler([&] {
        for (;;) {
            try {
                (void)m.load<uint64_t>(pool + last);
            } catch (const UnmappedMemory& fault) {
                if (fault.uffd) break;
            }
        }
        seen = m.load<uint64_t>(shadow + last);
        filled = m.uffd_fill(pool + last, shadow + last, PAGE, true);
    });
    check(m.mremap_dontunmap(pool, LIVE, shadow) == static_cast<int64_t>(shadow), "move under a reader");
    handler.join();
    check(seen == (last | 1), "a read of the destination during the move returns the moved data");
    check(filled == static_cast<int64_t>(PAGE) && m.load<uint64_t>(pool + last) == (last | 1),
          "a fill from the destination installs the moved data");
}

static void resolve_bus(int, siginfo_t* info, void*) {
    if (!Memory::resolve_host_userfault(info->si_addr)) _exit(3);
}

// A thread that passed its page check before another emptied the page still makes the host access. Reading the window
// directly is that thread: the host must hold it until the fill, not hand it the empty page.
static void access_past_check() {
    struct sigaction sa{};
    sa.sa_sigaction = resolve_bus;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGBUS, &sa, nullptr);
    Memory::enable_host_userfault();
    constexpr uint64_t SIZE = 8 * PAGE;
    for (const bool host_moves : {true, false}) {
        Memory m(false, Memory::WINDOW_SIZE_MIN);
        m.set_host_page_moves(host_moves);
        m.enable_uffd_tracking();
        const uint64_t pool = m.mmap_alloc(SIZE, 0, true, READ_WRITE), shadow = m.mmap_alloc(SIZE, 0, true, READ_WRITE);
        const auto* raw = reinterpret_cast<const volatile uint64_t*>(m.direct_window() + pool);
        auto filled_later = [&](uint64_t at, uint64_t from, bool copy) {
            return std::thread([&m, at, from, copy] {
                usleep(20000);
                (void)m.uffd_fill(at, from, PAGE, copy);
            });
        };
        for (int cycle = 0; cycle < 2; ++cycle) {  // the second move finds the host mapping in one piece again
            m.store<uint64_t>(pool, 7 + cycle);
            m.store<uint64_t>(pool + PAGE, 9);
            check(m.uffd_register(pool, SIZE, true) == 0, "register before the move, as ART does linear alloc");
            check(m.mremap_dontunmap(pool, SIZE, shadow) == static_cast<int64_t>(shadow), "move the registered pool");
            if (!m.host_userfault_armed(pool)) {
                std::puts("memory_dontunmap: no host userfaultfd here; stale accesses are not checked");
                return;
            }
            std::thread copy = filled_later(pool, shadow, true);
            check(raw[0] == 7u + cycle, "an access past its check waits for the copy");
            copy.join();
            std::thread zero = filled_later(pool + PAGE, 0, false);
            check(raw[PAGE / 8] == 0, "an access past its check waits for the zero page");
            zero.join();
            check(m.uffd_register(pool, SIZE, false) == 0 && !m.host_userfault_armed(pool) && raw[2 * PAGE / 8] == 0,
                  "an unregistered page is ordinary memory again");
        }
        // A registered range that is discarded, and one with nothing in it when registered (ART's object heap).
        m.store<uint64_t>(pool, 11);
        check(m.uffd_register(pool, SIZE, true) == 0 && m.host_userfault_armed(pool), "a range with data is armed as it is registered");
        m.madvise_dontneed(pool, PAGE);
        check(m.host_userfault_armed(pool), "a discard arms the registered pages");
        std::thread refill = filled_later(pool, shadow, true);
        check(raw[0] == 8, "an access past its check waits after a discard");
        refill.join();
        check(m.uffd_register(pool, SIZE, false) == 0, "unregister");
        m.madvise_dontneed(pool, SIZE);
        check(m.uffd_register(pool, SIZE, true) == 0 && m.host_userfault_armed(pool + SIZE - PAGE),
              "an empty range is armed as it is registered");
        // Bifrost's own copy out of an armed range, and a new mapping over one, must not meet the registration.
        const uint64_t grown = m.mremap_grow(pool, SIZE, 4 * SIZE);
        check(grown && m.load<uint64_t>(grown) == 0 && !m.host_userfault_armed(pool), "mremap copies an armed range");
        const uint64_t again = m.mmap_alloc(SIZE, 0, true, READ_WRITE);
        check(m.uffd_register(again, SIZE, true) == 0, "register a fresh range");
        m.madvise_dontneed(again, SIZE);
        check(m.mmap_fixed_replace(again, SIZE, true, true) == again && !m.host_userfault_armed(again) &&
                  *reinterpret_cast<const volatile uint64_t*>(m.direct_window() + again) == 0,
              "a new mapping over an armed range is ordinary memory");
    }
}

// One run of equal guest permissions can span several host mappings, which the host refuses to move at once.
static void move_across_host_mappings() {
    Memory m(false, Memory::WINDOW_SIZE_MIN);
    m.enable_uffd_tracking();
    constexpr uint64_t PAGES = 13;
    const uint64_t pool = m.mmap_alloc(PAGES * PAGE, 0, true, READ_WRITE), shadow = m.mmap_alloc(PAGES * PAGE, 0, true, READ_WRITE);
    for (uint64_t p = 0; p < PAGES; ++p) m.store<uint64_t>(pool + p * PAGE, p + 1);
    check(::madvise(const_cast<uint8_t*>(m.direct_window()) + pool + 5 * PAGE, 3 * PAGE, MADV_DONTDUMP) == 0, "split the host mapping");
    check(m.mremap_dontunmap(pool, PAGES * PAGE, shadow) == static_cast<int64_t>(shadow), "move across host mappings");
    bool moved = true;
    for (uint64_t p = 0; p < PAGES; ++p)
        moved &= m.load<uint64_t>(shadow + p * PAGE) == p + 1 && m.load<uint64_t>(pool + p * PAGE) == 0;
    check(moved, "every part arrives and leaves the old range empty");
}

// Whether this host moves page tables with MREMAP_DONTUNMAP (Linux 5.7 and later).
static bool host_has_dontunmap() {
    void* res = ::mmap(nullptr, 2 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (res == MAP_FAILED) return false;
    auto* base = static_cast<uint8_t*>(res);
    const bool ok = ::mremap(base, PAGE, PAGE, MREMAP_MAYMOVE | MREMAP_FIXED | MREMAP_DONTUNMAP, base + PAGE) != MAP_FAILED;
    ::munmap(res, 2 * PAGE);
    return ok;
}

int main() {
    const Result copied = run(false);
    const Result moved = run(true);
    check(copied.heap_flags == moved.heap_flags && copied.from_flags == moved.from_flags,
          "the host move leaves the page flags the copy leaves");
    std::printf("memory_dontunmap: 1 GiB pool, 64 MiB live: copy %.1f ms, host move %.1f ms\n", copied.ms, moved.ms);
    if (host_has_dontunmap())
        check(moved.ms * 2 < copied.ms, "the host move costs less than half the copy");
    else
        std::puts("memory_dontunmap: this kernel has no MREMAP_DONTUNMAP; both runs copied");
    destination_during_move();
    move_across_host_mappings();
    access_past_check();  // last: arming stays enabled for the process
    std::puts("memory_dontunmap: ALL PASS");
    return 0;
}
