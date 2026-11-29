// ART's CMC GC moves its 512 MiB-1 GiB pools with MREMAP_DONTUNMAP on every collection, under the exclusive memory lock.
// The host's own page-table move must leave the same guest-visible state as the copy that hosts without it take (contents,
// permissions, userfaultfd bits on both ranges), and must not cost a scan of the pool: scanning and copying stalled every
// thread that maps memory for 25-30 ms per collection (Subway Surfers' render thread, through its GL buffer maps).
#include "System/Memory/Memory.hpp"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/mman.h>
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
    std::puts("memory_dontunmap: ALL PASS");
    return 0;
}
